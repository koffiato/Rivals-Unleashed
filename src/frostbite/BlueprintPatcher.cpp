// SPDX-License-Identifier: MIT
#include "frostbite/BlueprintPatcher.h"

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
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
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ru::fb_patch {
namespace {

// NFS14.exe v1.4.0.0 x64 section virtual address bounds (ImageBase = 0x140000000).
constexpr uintptr_t kExeBase       = 0x140000000ULL;
constexpr uintptr_t kExeScanEnd    = 0x1420BD000ULL;
constexpr uintptr_t kCodeStart     = 0x140001000ULL;
constexpr uintptr_t kCodeEnd       = 0x1413A961CULL; // End of .text + ctr
constexpr uintptr_t kRdataStart    = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd      = 0x1419F0288ULL;
constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

// EntityBus / FullEntityBus module range and vtable block in .rdata.
constexpr uintptr_t kEntityBusTextStart   = 0x140230000ULL;
constexpr uintptr_t kEntityBusTextEnd     = 0x140247000ULL;
constexpr uintptr_t kEntityBusDtorStart   = 0x140235240ULL;
constexpr uintptr_t kEntityBusDtorEnd     = 0x1402354C0ULL;
constexpr uintptr_t kEntityBusVtableStart = 0x14141C200ULL;
constexpr uintptr_t kEntityBusVtableEnd   = 0x14141C920ULL;

// Verified Frostbite 3 EntityFactory / EntityBus entry points in NFS14.exe (.pdata verified).
constexpr uintptr_t kAddrEntityFactoryInternalCreate  = 0x14020EA20ULL;
constexpr uintptr_t kAddrEntityBusCreateFieldOverride = 0x14023FC00ULL;

// Frostbite 32-bit FNV-1 field hashes for Schematics PropertyConnection rewiring.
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

// Immutable reflection lookup tables populated once via EnsureCatalogReady() (with bounded early-boot retry).
SRWLOCK g_catalogLock = SRWLOCK_INIT;
int g_catalogAttempts = 0;
std::atomic<bool> g_catalogValid{false};
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_vtableToClassInfo;
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_dataBusVtables;
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_refObjVtables;
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_prefabBpVtables;
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_objectBpVtables;
std::unordered_set<uintptr_t> g_levelBusVtables;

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

// Runtime state protected by slim reader/writer lock.
SRWLOCK g_stateLock = SRWLOCK_INIT;
std::unordered_set<const void*> g_visitedBuses;
std::unordered_set<uintptr_t>   g_scannedEntityBuses;
std::unordered_set<const void*> g_interpolatedMultipliers;

// Persistent mid-hooks kept alive for process lifetime.
std::vector<SafetyHookMid> g_entityBusCtorHooks;
SafetyHookMid g_entityFactoryCreateHook{};
SafetyHookMid g_fieldOverrideHook{};
std::atomic<bool> g_installed{false};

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

// Overflow-safe & readability-verified ITypedObject::getType() leaf thunk resolver.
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
    g_vtableToClassInfo.reserve(4600);
    const fb::ClassInfo* dataBusClass  = nullptr;
    const fb::ClassInfo* refObjClass   = nullptr;
    const fb::ClassInfo* prefabBpClass = nullptr;
    const fb::ClassInfo* objectBpClass = nullptr;

    // Verify ValueTypeInfo size for PropertyConnection (0x141F303C0 -> 0x20 bytes in NFS14.exe).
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

    // 1. Primary source: walk ClassInfo entries in typeinfo and extract m_defaultInstance->__vftable.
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

        const auto defInstAddr = reinterpret_cast<uintptr_t>(ci->getDefaultInstance());
        if (defInstAddr >= 0x10000ULL && defInstAddr <= 0x00007FFFFFFEFFFFULL &&
            mem::IsMemoryReadable(defInstAddr, sizeof(uintptr_t))) {
            const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(defInstAddr);
            if (mem::IsRangeWithin(vt, sizeof(uintptr_t), kRdataStart, kRdataEnd) &&
                cache.IsReadable(vt, sizeof(uintptr_t))) {
                g_vtableToClassInfo.emplace(vt, ci);
            }
        }
    }

    // 2. Secondary source: overflow-safe scan of .rdata ITypedObject::getType() leaf thunks.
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
        g_vtableToClassInfo.emplace(vt, ci);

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

    for (const auto& [vt, ci] : g_vtableToClassInfo) {
        if (IsClassDerivedFrom(cache, ci, "DataBusData")) {
            g_dataBusVtables.emplace(vt, ci);
            if (IsClassDerivedFrom(cache, ci, "PrefabBlueprint")) {
                g_prefabBpVtables.emplace(vt, ci);
            } else if (IsClassDerivedFrom(cache, ci, "ObjectBlueprint")) {
                g_objectBpVtables.emplace(vt, ci);
            }
            if (IsClassDerivedFrom(cache, ci, "SubWorldData") ||
                IsClassDerivedFrom(cache, ci, "WorldPartData")) {
                g_levelBusVtables.insert(vt);
            }
        } else if (IsClassDerivedFrom(cache, ci, "ReferenceObjectData")) {
            g_refObjVtables.emplace(vt, ci);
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
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ClearCatalogTables() {
    g_vtableToClassInfo.clear();
    g_dataBusVtables.clear();
    g_refObjVtables.clear();
    g_prefabBpVtables.clear();
    g_objectBpVtables.clear();
    g_levelBusVtables.clear();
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

    if (g_vtableToClassInfo.empty() || g_dataBusVtables.empty()) {
        log::Warn("BlueprintPatcher: reflection catalog not ready yet (%zu vtables, %zu DataBusData; attempt %d/4).",
                  g_vtableToClassInfo.size(), g_dataBusVtables.size(), g_catalogAttempts);
        ClearCatalogTables();
        ReleaseSRWLockExclusive(&g_catalogLock);
        return;
    }

    log::Info(
        "BlueprintPatcher catalog: %zu ITypedObject vtables (%zu DataBusData, %zu PrefabBp, %zu RefObj), "
        "PropertyConnections=+0x%zX (stride=0x%zX), RefObj::Blueprint=+0x%zX, PrefabBp::Objects=+0x%zX",
        g_vtableToClassInfo.size(),
        g_dataBusVtables.size(),
        g_prefabBpVtables.size(),
        g_refObjVtables.size(),
        g_propConnOffset,
        g_propConnStride,
        g_refObjBlueprintOffset,
        g_prefabObjectsOffset);

    g_catalogValid.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_catalogLock);
}

// Fast zero-syscall rejection of nulls, unaligned ints, code/rdata addresses, and thread stack pointers.
__forceinline bool IsPlausibleInstanceAddr(uintptr_t addr) noexcept {
    if (addr < 0x100000ULL || addr > 0x00007FFFFFFEFFFFULL || (addr & 0x7ULL) != 0) {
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

const char* TryGetObjectTypeName(const void* obj) {
    const auto addr = reinterpret_cast<uintptr_t>(obj);
    if (!IsPlausibleInstanceAddr(addr) || !mem::IsMemoryReadable(addr, sizeof(fb::DataContainer))) {
        return nullptr;
    }
    const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(addr);
    if (!mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        return nullptr;
    }
    const auto it = g_vtableToClassInfo.find(vft);
    return (it != g_vtableToClassInfo.end()) ? SafeGetClassNameRuntime(it->second) : nullptr;
}

const char* TryGetAssetName(uintptr_t busAddr) {
    // Asset::m_name sits at +0x10 (const char* m_chars).
    const uintptr_t strPtr = *reinterpret_cast<const uintptr_t*>(busAddr + 0x10);
    if (strPtr == 0 || strPtr > 0x00007FFFFFFEFFFFULL) {
        return "<unnamed>";
    }
    if (!mem::IsMemoryReadable(strPtr, 4)) {
        return "<unnamed>";
    }
    const auto* chars = reinterpret_cast<const char*>(strPtr);
    for (size_t i = 0; i < 160; ++i) {
        if (!mem::IsMemoryReadable(strPtr + i, 1)) {
            return "<unnamed>";
        }
        const unsigned char c = static_cast<unsigned char>(chars[i]);
        if (c == '\0') {
            return (i > 0) ? chars : "<unnamed>";
        }
        if (c < 0x20 || c > 0x7E) {
            return "<unnamed>";
        }
    }
    return "<unnamed>";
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

void WriteInt32Safe(fb::s32* target, fb::s32 newValue) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(target, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT) {
        const DWORD prot = mbi.Protect & 0xFF;
        if ((mbi.Protect & PAGE_GUARD) == 0 &&
            (prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
             prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY)) {
            *target = newValue;
            return;
        }
    }
    mem::PatchBytes(reinterpret_cast<uintptr_t>(target), &newValue, sizeof(newValue));
}

void CollectChildRefObjectBlueprint(uintptr_t objAddr, std::vector<uintptr_t>& outChildren) {
    if (!IsPlausibleInstanceAddr(objAddr) ||
        !mem::IsMemoryReadable(objAddr, g_refObjBlueprintOffset + sizeof(uintptr_t))) {
        return;
    }
    const uintptr_t objVft = *reinterpret_cast<const uintptr_t*>(objAddr);
    if (!mem::IsRangeWithin(objVft, sizeof(uintptr_t), kRdataStart, kRdataEnd) ||
        !g_refObjVtables.contains(objVft)) {
        return;
    }
    const uintptr_t childBp = *reinterpret_cast<const uintptr_t*>(objAddr + g_refObjBlueprintOffset);
    if (IsPlausibleInstanceAddr(childBp)) {
        outChildren.push_back(childBp);
    }
}

void PatchDataBusIfNeeded(uintptr_t busAddr, int depth = 0) {
    if (depth > 6 || !IsPlausibleInstanceAddr(busAddr)) {
        return;
    }

    const void* busKey = reinterpret_cast<const void*>(busAddr);

    AcquireSRWLockShared(&g_stateLock);
    const bool alreadySeen = g_visitedBuses.contains(busKey);
    ReleaseSRWLockShared(&g_stateLock);
    if (alreadySeen) {
        return;
    }

    if (!mem::IsMemoryReadable(busAddr, g_propConnOffset + sizeof(uintptr_t))) {
        return;
    }
    const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(busAddr);
    if (!mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd) ||
        !g_dataBusVtables.contains(vft)) {
        return;
    }

    AcquireSRWLockExclusive(&g_stateLock);
    const auto [_, inserted] = g_visitedBuses.insert(busKey);
    if (!inserted) {
        ReleaseSRWLockExclusive(&g_stateLock);
        return;
    }

    const char* assetName = TryGetAssetName(busAddr);
    char normPath[192]{};
    NormalizeAssetPath(assetName, normPath);

    // Strictly protect level / SubWorldData / WorldPartData schematics (e.g. 'Levels/HP2/Freedrive')
    // where RaceVehicleComponentProxyData connections run on server/spawn logic before interpolation!
    // Scope client rewiring 1:1 to Frosty's RivalsUnlocked.fbmod asset domains:
    //   - Rule A Transform: UI/* and Audio/* (CopHUD, RacerHUD, CollectiblesOffCarLogic, SharedRaceVehicleAudio, SirenAudio)
    //   - Rule A RPM:       UI/Hud/* ONLY (CopHUD, RacerHUD — SharedRaceVehicleAudio keeps raw RPM!)
    //   - Rule B Weapon:    Weapons/* and UI/* (EMPWeapon, EMPRacerWeapon)
    //   - Rule C Reticule:  UI/* (TargetReticule)
    const bool isLevelAsset =
        (normPath[0] == '\0') ||
        g_levelBusVtables.contains(vft) ||
        StartsWithPrefix(normPath, "levels/");

    const bool allowRuleATransform =
        g_enableRuleA && !isLevelAsset &&
        (StartsWithPrefix(normPath, "ui/") || StartsWithPrefix(normPath, "audio/"));
    const bool allowRuleARpm =
        g_enableRuleA && !isLevelAsset &&
        StartsWithPrefix(normPath, "ui/hud/");
    const bool allowRuleB =
        g_enableRuleBC && !isLevelAsset &&
        (StartsWithPrefix(normPath, "weapons/") || StartsWithPrefix(normPath, "ui/"));
    const bool allowRuleC =
        g_enableRuleBC && !isLevelAsset &&
        StartsWithPrefix(normPath, "ui/");

    size_t patchedCount = 0;

    if (allowRuleATransform || allowRuleARpm || allowRuleB || allowRuleC) {
        auto* connsBytes = *reinterpret_cast<uint8_t* const*>(busAddr + g_propConnOffset);
        const auto connsAddr = reinterpret_cast<uintptr_t>(connsBytes);

        if (connsBytes != nullptr && connsAddr >= 0x10000ULL && connsAddr <= 0x00007FFFFFFEFFFFULL &&
            mem::IsMemoryReadable(connsAddr - sizeof(fb::s32), sizeof(fb::s32))) {
            const fb::s32 count = *(reinterpret_cast<const fb::s32*>(connsBytes) - 1);
            if (count > 0 && count <= 4096) {
                const size_t arrayBytes = static_cast<size_t>(count) * g_propConnStride;
                if (mem::IsMemoryReadable(connsAddr, arrayBytes)) {
                    for (fb::s32 i = 0; i < count; ++i) {
                        auto& conn = *reinterpret_cast<fb::PropertyConnection*>(
                            connsBytes + static_cast<size_t>(i) * g_propConnStride);
                        const char* srcType = TryGetObjectTypeName(conn.source);
                        if (!srcType) {
                            continue;
                        }

                        // Rule A: RaceVehicleComponentProxyData -> InterpolatedTransform & HUD-only InterpolatedRpm
                        if ((allowRuleATransform || allowRuleARpm) &&
                            std::strcmp(srcType, "RaceVehicleComponentProxyData") == 0) {
                            if (allowRuleATransform && conn.sourceFieldId == kField_RaceVehicleTransform) {
                                WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedTransform);
                                ++patchedCount;
                            } else if (allowRuleARpm && conn.sourceFieldId == kField_RPM) {
                                WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedRpm);
                                ++patchedCount;
                            }
                        }
                        // Rule B: VehicleWeaponEntityData -> InterpolatedTransform ONLY when targeting WeaponTransform
                        else if (allowRuleB &&
                                 std::strcmp(srcType, "VehicleWeaponEntityData") == 0 &&
                                 conn.targetFieldId == kField_WeaponTransform) {
                            if (conn.sourceFieldId == kField_Transform) {
                                WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedTransform);
                                ++patchedCount;
                            }
                        }
                        // Rule C: TransformMultiplierEntityData -> InterpolatedOut when targeting TargetTransform / BlueprintTransform
                        else if (allowRuleC &&
                                 std::strcmp(srcType, "TransformMultiplierEntityData") == 0 &&
                                 (conn.targetFieldId == kField_TargetTransform ||
                                  conn.targetFieldId == kField_BlueprintTransform)) {
                            if (conn.sourceFieldId == kField_Out) {
                                WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedOut);
                                g_interpolatedMultipliers.insert(conn.source);
                                ++patchedCount;
                            } else if (conn.sourceFieldId == kField_InterpolatedOut) {
                                g_interpolatedMultipliers.insert(conn.source);
                            }
                        }
                    }
                }
            }
        }
    }

    // Collect nested ReferenceObjectData::Blueprint children from PrefabBlueprint::Objects / ObjectBlueprint::Object
    // before releasing g_stateLock so sub-prefabs (SharedRaceVehicleAudio, CopHUD, EMPWeapon, etc.) are always visited.
    std::vector<uintptr_t> childBlueprints;
    if (g_prefabBpVtables.contains(vft) &&
        mem::IsMemoryReadable(busAddr + g_prefabObjectsOffset, sizeof(uintptr_t))) {
        const auto* objArray = *reinterpret_cast<const uintptr_t* const*>(busAddr + g_prefabObjectsOffset);
        const auto arrAddr = reinterpret_cast<uintptr_t>(objArray);
        if (objArray != nullptr && arrAddr >= 0x10000ULL && arrAddr <= 0x00007FFFFFFEFFFFULL &&
            mem::IsMemoryReadable(arrAddr - sizeof(fb::s32), sizeof(fb::s32))) {
            const fb::s32 objCount = *(reinterpret_cast<const fb::s32*>(objArray) - 1);
            if (objCount > 0 && objCount <= 8192 &&
                mem::IsMemoryReadable(arrAddr, static_cast<size_t>(objCount) * sizeof(uintptr_t))) {
                for (fb::s32 i = 0; i < objCount; ++i) {
                    CollectChildRefObjectBlueprint(objArray[i], childBlueprints);
                }
            }
        }
    } else if (g_objectBpVtables.contains(vft) &&
               mem::IsMemoryReadable(busAddr + g_objectBpObjectOffset, sizeof(uintptr_t))) {
        const uintptr_t rootObj = *reinterpret_cast<const uintptr_t*>(busAddr + g_objectBpObjectOffset);
        CollectChildRefObjectBlueprint(rootObj, childBlueprints);
    }

    ReleaseSRWLockExclusive(&g_stateLock);

    if (patchedCount > 0) {
        log::Info("BlueprintPatcher: rewired %zu PropertyConnection(s) in '%s'", patchedCount, assetName);
    }

    for (uintptr_t childBp : childBlueprints) {
        PatchDataBusIfNeeded(childBp, depth + 1);
    }
}

void InspectCandidatePtr(uintptr_t candidate) {
    if (!IsPlausibleInstanceAddr(candidate)) {
        return;
    }

    AcquireSRWLockShared(&g_stateLock);
    const bool alreadyVisited = g_visitedBuses.contains(reinterpret_cast<const void*>(candidate));
    ReleaseSRWLockShared(&g_stateLock);
    if (alreadyVisited) {
        return;
    }

    if (!mem::IsMemoryReadable(candidate, sizeof(uintptr_t) * 2)) {
        return;
    }

    const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(candidate);
    if (!mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        return;
    }

    if (g_dataBusVtables.contains(vft)) {
        PatchDataBusIfNeeded(candidate, 0);
        return;
    }

    if (g_refObjVtables.contains(vft)) {
        if (mem::IsMemoryReadable(candidate + g_refObjBlueprintOffset, sizeof(uintptr_t))) {
            const uintptr_t childBp = *reinterpret_cast<const uintptr_t*>(candidate + g_refObjBlueprintOffset);
            PatchDataBusIfNeeded(childBp, 0);
        }
    }
}

void ScanEntityBusObjectForDataBus(uintptr_t entityBusAddr) {
    if (!IsPlausibleInstanceAddr(entityBusAddr)) {
        return;
    }

    AcquireSRWLockShared(&g_stateLock);
    const bool alreadyScanned = g_scannedEntityBuses.contains(entityBusAddr);
    ReleaseSRWLockShared(&g_stateLock);
    if (alreadyScanned) {
        return;
    }

    AcquireSRWLockExclusive(&g_stateLock);
    const auto [_, inserted] = g_scannedEntityBuses.insert(entityBusAddr);
    ReleaseSRWLockExclusive(&g_stateLock);
    if (!inserted) {
        return;
    }

    if (!mem::IsMemoryReadable(entityBusAddr, 0x58)) {
        return;
    }
    for (size_t off = 0x08; off <= 0x50; off += sizeof(uintptr_t)) {
        const uintptr_t fieldPtr = *reinterpret_cast<const uintptr_t*>(entityBusAddr + off);
        if (IsPlausibleInstanceAddr(fieldPtr)) {
            InspectCandidatePtr(fieldPtr);
        }
    }
}

void OnEntityBusConstructorEntry(SafetyHookContext& ctx) {
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    // If a heap address previously used by an EntityBus is recycled for a new EntityBus, allow re-scanning it.
    if (IsPlausibleInstanceAddr(ctx.rcx)) {
        AcquireSRWLockShared(&g_stateLock);
        const bool wasScanned = g_scannedEntityBuses.contains(ctx.rcx);
        ReleaseSRWLockShared(&g_stateLock);
        if (wasScanned) {
            AcquireSRWLockExclusive(&g_stateLock);
            g_scannedEntityBuses.erase(ctx.rcx);
            ReleaseSRWLockExclusive(&g_stateLock);
        }
    }

    InspectCandidatePtr(ctx.rcx);
    InspectCandidatePtr(ctx.rdx);
    InspectCandidatePtr(ctx.r8);
    InspectCandidatePtr(ctx.r9);

    if (ctx.rsp >= 0x10000ULL && ctx.rsp <= 0x00007FFFFFFEFFFFULL && mem::IsMemoryReadable(ctx.rsp + 0x28, 0x28)) {
        for (size_t off = 0x28; off <= 0x48; off += sizeof(uintptr_t)) {
            InspectCandidatePtr(*reinterpret_cast<const uintptr_t*>(ctx.rsp + off));
        }
    }
}

void TryInspectEntityFactoryParams(uintptr_t paramsAddr) {
    // EntityFactoryParams is frequently constructed on the caller's stack (16-byte aligned due to
    // EntityCreationInfo::transform), so validate alignment, readability, and vtable membership directly
    // instead of rejecting stack addresses via IsPlausibleInstanceAddr(paramsAddr).
    if (paramsAddr < 0x100000ULL || paramsAddr > 0x00007FFFFFFEFFFFULL || (paramsAddr & 0xFULL) != 0) {
        return;
    }
    if (!mem::IsMemoryReadable(paramsAddr, sizeof(fb::EntityFactoryParams))) {
        return;
    }
    const uintptr_t paramsVft = *reinterpret_cast<const uintptr_t*>(paramsAddr);
    if (!mem::IsRangeWithin(paramsVft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
        return;
    }
    const auto* params = reinterpret_cast<const fb::EntityFactoryParams*>(paramsAddr);
    const auto dataAddr = reinterpret_cast<uintptr_t>(params->data);
    if (!IsPlausibleInstanceAddr(dataAddr) || !mem::IsMemoryReadable(dataAddr, sizeof(fb::DataContainer))) {
        return;
    }
    const uintptr_t dataVft = *reinterpret_cast<const uintptr_t*>(dataAddr);
    if (!g_vtableToClassInfo.contains(dataVft)) {
        return;
    }
    InspectCandidatePtr(dataAddr);
    if (params->base.entityBus) {
        ScanEntityBusObjectForDataBus(reinterpret_cast<uintptr_t>(params->base.entityBus));
    }
}

void OnEntityFactoryInternalCreate(SafetyHookContext& ctx) {
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    TryInspectEntityFactoryParams(ctx.rcx);
    TryInspectEntityFactoryParams(ctx.rdx);
}

void OnEntityBusCreateFieldOverride(SafetyHookContext& ctx) {
    EnsureCatalogReady();
    if (!g_catalogValid.load(std::memory_order_acquire)) {
        return;
    }

    ScanEntityBusObjectForDataBus(ctx.rcx);
}

void DiscoverEntityBusCtorsBody(std::vector<uintptr_t>* outTargets) noexcept {
    if (!mem::IsMemoryReadable(kEntityBusTextStart, kEntityBusTextEnd - kEntityBusTextStart)) {
        return;
    }

    const auto* bytes = reinterpret_cast<const uint8_t*>(kEntityBusTextStart);
    const size_t len = kEntityBusTextEnd - kEntityBusTextStart;

    for (size_t i = 0; i + 7 <= len; ++i) {
        const uint8_t rex = bytes[i];
        if ((rex != 0x48 && rex != 0x4C) || bytes[i + 1] != 0x8D || (bytes[i + 2] & 0xC7) != 0x05) {
            continue;
        }
        const uintptr_t insnAddr = kEntityBusTextStart + i;
        const int32_t disp = *reinterpret_cast<const int32_t*>(bytes + i + 3);
        const uintptr_t target = static_cast<uintptr_t>(static_cast<intptr_t>(insnAddr + 7) + disp);
        if (!mem::IsRangeWithin(target, sizeof(uintptr_t), kEntityBusVtableStart, kEntityBusVtableEnd)) {
            continue;
        }

        DWORD64 imageBase = 0;
        RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(insnAddr, &imageBase, nullptr);
        if (!rf || imageBase != kExeBase) {
            continue;
        }
        const uintptr_t fnStart = imageBase + rf->BeginAddress;
        const uint32_t fnSize = rf->EndAddress - rf->BeginAddress;
        if (fnSize < 24 || (fnStart >= kEntityBusDtorStart && fnStart <= kEntityBusDtorEnd)) {
            continue;
        }
        if (!mem::IsRangeWithin(fnStart, 16, kEntityBusTextStart, kEntityBusTextEnd)) {
            continue;
        }
        outTargets->push_back(fnStart);
    }
}

bool DiscoverEntityBusCtorsSeh(std::vector<uintptr_t>* outTargets) noexcept {
    __try {
        DiscoverEntityBusCtorsBody(outTargets);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void InstallEntityBusConstructorHooks() {
    std::vector<uintptr_t> rawTargets;
    rawTargets.reserve(32);
    if (!DiscoverEntityBusCtorsSeh(&rawTargets)) {
        log::Warn("BlueprintPatcher: SEH caught exception scanning EntityBus constructors.");
        return;
    }

    std::sort(rawTargets.begin(), rawTargets.end());
    rawTargets.erase(std::unique(rawTargets.begin(), rawTargets.end()), rawTargets.end());

    for (uintptr_t fnStart : rawTargets) {
        auto hookRes = SafetyHookMid::create(reinterpret_cast<void*>(fnStart), &OnEntityBusConstructorEntry);
        if (hookRes) {
            g_entityBusCtorHooks.push_back(std::move(*hookRes));
            log::Debug("BlueprintPatcher: hooked EntityBus ctor/factory at 0x%llX", static_cast<unsigned long long>(fnStart));
        } else {
            log::Warn("BlueprintPatcher: could not attach MidHook to EntityBus ctor at 0x%llX", static_cast<unsigned long long>(fnStart));
        }
    }
}

} // namespace

void InstallBlueprintPatcher() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    const Config& cfg = Config::Get();
    g_enableRuleA  = cfg.enableVehicleAndCamera;
    g_enableRuleBC = cfg.enableUIAndHud;

    if (!g_enableRuleA && !g_enableRuleBC) {
        log::Info("BlueprintPatcher: vehicle and UI interpolation disabled; skipping blueprint hooks.");
        return;
    }

    // Eagerly build the reflection catalog if typeinfo is already constructed (verified safe via
    // overflow-safe bounds + ReadableRangeCache + SEH); if still early, EnsureCatalogReady() retries lazily.
    EnsureCatalogReady();

    InstallEntityBusConstructorHooks();

    if (mem::IsMemoryReadable(kAddrEntityFactoryInternalCreate, 16)) {
        if (auto res = SafetyHookMid::create(
                reinterpret_cast<void*>(kAddrEntityFactoryInternalCreate),
                &OnEntityFactoryInternalCreate)) {
            g_entityFactoryCreateHook = std::move(*res);
        } else {
            log::Warn("BlueprintPatcher: failed to hook EntityFactory::internalCreate (0x14020EA20).");
        }
    }

    if (mem::IsMemoryReadable(kAddrEntityBusCreateFieldOverride, 16)) {
        if (auto res = SafetyHookMid::create(
                reinterpret_cast<void*>(kAddrEntityBusCreateFieldOverride),
                &OnEntityBusCreateFieldOverride)) {
            g_fieldOverrideHook = std::move(*res);
        } else {
            log::Warn("BlueprintPatcher: failed to hook EntityBus::internalCreateFieldOverride (0x14023FC00).");
        }
    }

    log::Info(
        "BlueprintPatcher active (%zu EntityBus ctor hooks + EntityFactory/FieldOverride hooks).",
        g_entityBusCtorHooks.size());
}

bool IsInterpolatedMultiplierData(const void* dataContainerPtr) {
    if (!dataContainerPtr) {
        return false;
    }
    AcquireSRWLockShared(&g_stateLock);
    const bool found = g_interpolatedMultipliers.contains(dataContainerPtr);
    ReleaseSRWLockShared(&g_stateLock);
    return found;
}

} // namespace ru::fb_patch
