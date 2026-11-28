// SPDX-License-Identifier: MIT
#include "frostbite/BlueprintPatcher.h"

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <winnt.h>
#include <safetyhook.hpp>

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
// Both .text and ctr hold executable functions (including ITypedObject::getType thunks).
constexpr uintptr_t kExeBase       = 0x140000000ULL;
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

// Verified Frostbite 3 EntityFactory / EntityBus entry points in NFS14.exe.
constexpr uintptr_t kAddrEntityFactoryInternalCreate     = 0x14020EA20ULL;
constexpr uintptr_t kAddrEntityBusCreateFieldOverride    = 0x14023FC00ULL;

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

// Immutable reflection lookup tables populated once during InstallBlueprintPatcher().
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_vtableToClassInfo;
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_dataBusVtables;
std::unordered_map<uintptr_t, const fb::ClassInfo*> g_refObjVtables;

size_t g_propConnOffset        = 0x18; // DataBusData::m_propertyConnections
size_t g_refObjBlueprintOffset = 0x60; // ReferenceObjectData::m_blueprint
bool   g_enableRuleA           = false;
bool   g_enableRuleBC          = false;

// Runtime state protected by slim reader/writer lock.
SRWLOCK g_stateLock = SRWLOCK_INIT;
std::unordered_set<const void*> g_visitedBuses;
std::unordered_set<const void*> g_interpolatedMultipliers;

// Persistent mid-hooks kept alive for process lifetime.
std::vector<SafetyHookMid> g_entityBusCtorHooks;
SafetyHookMid g_entityFactoryCreateHook{};
SafetyHookMid g_fieldOverrideHook{};
std::atomic<bool> g_installed{false};

bool IsInTypeInfoRange(uintptr_t addr, size_t sz = sizeof(fb::ClassInfo)) {
    return (addr >= kTypeInfoStart && addr + sz <= kTypeInfoEnd) ||
           (addr >= kDataStart && addr + sz <= kDataEnd);
}

bool IsValidRdataIdentifier(const char* str) {
    const auto addr = reinterpret_cast<uintptr_t>(str);
    if (addr < kRdataStart || addr + 2 >= kRdataEnd) {
        return false;
    }
    const size_t maxLen = std::min<size_t>(128, kRdataEnd - addr);
    if (str[0] == '\0') {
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

const char* SafeGetClassName(const fb::ClassInfo* ci) {
    const auto ciAddr = reinterpret_cast<uintptr_t>(ci);
    if (!IsInTypeInfoRange(ciAddr)) {
        return nullptr;
    }
    const fb::ClassInfoData* infoData = ci->getClassInfoData();
    const auto infoAddr = reinterpret_cast<uintptr_t>(infoData);
    if (!IsInTypeInfoRange(infoAddr, sizeof(fb::ClassInfoData)) &&
        !(infoAddr >= kRdataStart && infoAddr + sizeof(fb::ClassInfoData) <= kRdataEnd)) {
        return nullptr;
    }
    const char* name = infoData->basicInfo.name;
    return IsValidRdataIdentifier(name) ? name : nullptr;
}

bool IsClassDerivedFrom(const fb::ClassInfo* ci, const char* targetBaseName) {
    const fb::ClassInfo* cur = ci;
    for (int depth = 0; depth < 32 && cur != nullptr; ++depth) {
        const char* name = SafeGetClassName(cur);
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

bool FindFieldOffset(const fb::ClassInfo* ci, const char* fieldName, size_t& outOffset) {
    const fb::ClassInfo* cur = ci;
    for (int depth = 0; depth < 32 && cur != nullptr; ++depth) {
        if (!SafeGetClassName(cur)) {
            break;
        }
        const fb::ClassInfoData* data = cur->getClassInfoData();
        const fb::u8 count = data->basicInfo.fieldCount;
        const fb::FieldInfoData* fields = data->fields;
        const auto fieldsAddr = reinterpret_cast<uintptr_t>(fields);
        if (count > 0 && fields != nullptr) {
            const size_t byteSpan = static_cast<size_t>(count) * sizeof(fb::FieldInfoData);
            const bool inKnownSection =
                (fieldsAddr >= kFieldInfStart && fieldsAddr + byteSpan <= kFieldInfEnd) ||
                (fieldsAddr >= kTypeInfoStart && fieldsAddr + byteSpan <= kTypeInfoEnd) ||
                (fieldsAddr >= kRdataStart && fieldsAddr + byteSpan <= kRdataEnd);
            if (inKnownSection || mem::IsMemoryReadable(fieldsAddr, byteSpan)) {
                for (fb::u8 i = 0; i < count; ++i) {
                    const char* fname = fields[i].name;
                    if (IsValidRdataIdentifier(fname) && std::strcmp(fname, fieldName) == 0) {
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

// Resolves ITypedObject::getType() prologue (`lea rax, [rip + disp32]; ret`) to ClassInfo*.
const fb::ClassInfo* ResolveGetTypeThunk(uintptr_t fnAddr) {
    if (fnAddr < kCodeStart || fnAddr + 8 > kCodeEnd) {
        return nullptr;
    }
    const auto* code = reinterpret_cast<const uint8_t*>(fnAddr);
    if (code[0] == 0xE9) {
        const int32_t jmpDisp = *reinterpret_cast<const int32_t*>(code + 1);
        fnAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 5) + jmpDisp);
        if (fnAddr < kCodeStart || fnAddr + 8 > kCodeEnd) {
            return nullptr;
        }
        code = reinterpret_cast<const uint8_t*>(fnAddr);
    }

    if (code[0] == 0x48 && code[1] == 0x8D && code[2] == 0x05 && code[7] == 0xC3) {
        const int32_t disp = *reinterpret_cast<const int32_t*>(code + 3);
        const uintptr_t tiAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 7) + disp);
        const auto* ci = reinterpret_cast<const fb::ClassInfo*>(tiAddr);
        if (SafeGetClassName(ci) != nullptr) {
            return ci;
        }
    }
    return nullptr;
}

void BuildReflectionCatalog() {
    if (!mem::IsMemoryReadable(kRdataStart, kRdataEnd - kRdataStart) ||
        !mem::IsMemoryReadable(kCodeStart, 0x1000)) {
        log::Warn("BlueprintPatcher: .rdata/.text sections not readable during catalog scan.");
        return;
    }

    g_vtableToClassInfo.reserve(4096);
    const fb::ClassInfo* dataBusClass = nullptr;
    const fb::ClassInfo* refObjClass  = nullptr;

    for (uintptr_t vt = kRdataStart; vt + sizeof(uintptr_t) <= kRdataEnd; vt += sizeof(uintptr_t)) {
        const uintptr_t slot0 = *reinterpret_cast<const uintptr_t*>(vt);
        if (slot0 < kCodeStart || slot0 + 8 > kCodeEnd) {
            continue;
        }
        const fb::ClassInfo* ci = ResolveGetTypeThunk(slot0);
        if (!ci) {
            continue;
        }
        g_vtableToClassInfo.emplace(vt, ci);

        const char* cname = SafeGetClassName(ci);
        if (cname) {
            if (!dataBusClass && std::strcmp(cname, "DataBusData") == 0) {
                dataBusClass = ci;
            } else if (!refObjClass && std::strcmp(cname, "ReferenceObjectData") == 0) {
                refObjClass = ci;
            }
        }
    }

    for (const auto& [vt, ci] : g_vtableToClassInfo) {
        if (IsClassDerivedFrom(ci, "DataBusData")) {
            g_dataBusVtables.emplace(vt, ci);
            if (!dataBusClass && std::strcmp(SafeGetClassName(ci), "DataBusData") == 0) {
                dataBusClass = ci;
            }
        } else if (IsClassDerivedFrom(ci, "ReferenceObjectData")) {
            g_refObjVtables.emplace(vt, ci);
            if (!refObjClass && std::strcmp(SafeGetClassName(ci), "ReferenceObjectData") == 0) {
                refObjClass = ci;
            }
        }
    }

    // Fallback: locate base ClassInfo via superclass chain of any derived class if abstract base had no vtable.
    if (!dataBusClass && !g_dataBusVtables.empty()) {
        const fb::ClassInfo* cur = g_dataBusVtables.begin()->second;
        while (cur && SafeGetClassName(cur)) {
            if (std::strcmp(SafeGetClassName(cur), "DataBusData") == 0) {
                dataBusClass = cur;
                break;
            }
            cur = cur->getSuperClass();
        }
    }
    if (!refObjClass && !g_refObjVtables.empty()) {
        const fb::ClassInfo* cur = g_refObjVtables.begin()->second;
        while (cur && SafeGetClassName(cur)) {
            if (std::strcmp(SafeGetClassName(cur), "ReferenceObjectData") == 0) {
                refObjClass = cur;
                break;
            }
            cur = cur->getSuperClass();
        }
    }

    size_t resolvedOffset = 0;
    if (dataBusClass && FindFieldOffset(dataBusClass, "PropertyConnections", resolvedOffset) &&
        resolvedOffset >= 0x10 && resolvedOffset <= 0x80) {
        g_propConnOffset = resolvedOffset;
    }
    if (refObjClass && FindFieldOffset(refObjClass, "Blueprint", resolvedOffset) &&
        resolvedOffset >= 0x10 && resolvedOffset <= 0x100) {
        g_refObjBlueprintOffset = resolvedOffset;
    }

    log::Info(
        "BlueprintPatcher catalog: %zu ITypedObject vtables (%zu DataBusData, %zu ReferenceObjectData), "
        "PropertyConnections=+0x%zX, ReferenceObjectData::Blueprint=+0x%zX",
        g_vtableToClassInfo.size(),
        g_dataBusVtables.size(),
        g_refObjVtables.size(),
        g_propConnOffset,
        g_refObjBlueprintOffset);
}

// Fast zero-syscall rejection of nulls, unaligned ints, code/rdata addresses, and thread stack pointers.
__forceinline bool IsPlausibleInstanceAddr(uintptr_t addr) {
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
    if (vft < kRdataStart || vft + sizeof(uintptr_t) > kRdataEnd) {
        return nullptr;
    }
    const auto it = g_vtableToClassInfo.find(vft);
    return (it != g_vtableToClassInfo.end()) ? SafeGetClassName(it->second) : nullptr;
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

void WriteInt32Safe(fb::s32* target, fb::s32 newValue) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(target, &mbi, sizeof(mbi)) != 0 && mbi.State == MEM_COMMIT) {
        const DWORD prot = mbi.Protect & 0xFF;
        if (prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
            prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY) {
            *target = newValue;
            return;
        }
    }
    mem::PatchBytes(reinterpret_cast<uintptr_t>(target), &newValue, sizeof(newValue));
}

void PatchDataBusIfNeeded(uintptr_t busAddr) {
    if (!IsPlausibleInstanceAddr(busAddr)) {
        return;
    }

    const void* busKey = reinterpret_cast<const void*>(busAddr);

    // Fast path: shared lock lookup for already-processed DataBusData instances.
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
    if (vft < kRdataStart || vft + sizeof(uintptr_t) > kRdataEnd || !g_dataBusVtables.contains(vft)) {
        return;
    }

    AcquireSRWLockExclusive(&g_stateLock);
    const auto [_, inserted] = g_visitedBuses.insert(busKey);
    if (!inserted) {
        ReleaseSRWLockExclusive(&g_stateLock);
        return;
    }

    auto* conns = *reinterpret_cast<fb::PropertyConnection* const*>(busAddr + g_propConnOffset);
    const auto connsAddr = reinterpret_cast<uintptr_t>(conns);
    size_t patchedCount = 0;

    if (conns != nullptr && connsAddr >= 0x10000ULL &&
        mem::IsMemoryReadable(connsAddr - sizeof(fb::s32), sizeof(fb::s32))) {
        const fb::s32 count = *(reinterpret_cast<const fb::s32*>(conns) - 1);
        if (count > 0 && count <= 4096) {
            const size_t arrayBytes = static_cast<size_t>(count) * sizeof(fb::PropertyConnection);
            if (mem::IsMemoryReadable(connsAddr, arrayBytes)) {
                for (fb::s32 i = 0; i < count; ++i) {
                    fb::PropertyConnection& conn = conns[i];
                    const char* srcType = TryGetObjectTypeName(conn.source);
                    if (!srcType) {
                        continue;
                    }

                    // Rule A: RaceVehicleComponentProxyData -> InterpolatedTransform & InterpolatedRpm
                    // (SharedRaceVehicleAudio, SirenAudio, CollectiblesOffCarLogic, CopHUD, RacerHUD)
                    if (g_enableRuleA && std::strcmp(srcType, "RaceVehicleComponentProxyData") == 0) {
                        if (conn.sourceFieldId == kField_RaceVehicleTransform) {
                            WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedTransform);
                            ++patchedCount;
                        } else if (conn.sourceFieldId == kField_RPM) {
                            WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedRpm);
                            ++patchedCount;
                        }
                    }
                    // Rule B: VehicleWeaponEntityData -> InterpolatedTransform ONLY when targeting WeaponTransform
                    // (EMPWeapon & EMPRacerWeapon — leaves TargetingEntityData & v1.4 patch nodes untouched!)
                    else if (g_enableRuleBC &&
                             std::strcmp(srcType, "VehicleWeaponEntityData") == 0 &&
                             conn.targetFieldId == kField_WeaponTransform) {
                        if (conn.sourceFieldId == kField_Transform) {
                            WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedTransform);
                            ++patchedCount;
                        }
                    }
                    // Rule C: TransformMultiplierEntityData -> InterpolatedOut when targeting TargetTransform / BlueprintTransform
                    // (TargetReticule — replaces the 0xBADBADAF trans.z Frosty hack!)
                    else if (g_enableRuleBC &&
                             std::strcmp(srcType, "TransformMultiplierEntityData") == 0 &&
                             (conn.targetFieldId == kField_TargetTransform ||
                              conn.targetFieldId == kField_BlueprintTransform)) {
                        if (conn.sourceFieldId == kField_Out) {
                            WriteInt32Safe(&conn.sourceFieldId, kField_InterpolatedOut);
                            g_interpolatedMultipliers.insert(conn.source);
                            ++patchedCount;
                        } else if (conn.sourceFieldId == kField_InterpolatedOut) {
                            // Idempotent support if user also loaded a pre-patched Frosty bundle.
                            g_interpolatedMultipliers.insert(conn.source);
                        }
                    }
                }
            }
        }
    }

    const char* assetName = (patchedCount > 0) ? TryGetAssetName(busAddr) : nullptr;
    ReleaseSRWLockExclusive(&g_stateLock);

    if (patchedCount > 0) {
        log::Info("BlueprintPatcher: rewired %zu PropertyConnection(s) in '%s'", patchedCount, assetName);
    }
}

void InspectCandidatePtr(uintptr_t candidate) {
    if (!IsPlausibleInstanceAddr(candidate) || !mem::IsMemoryReadable(candidate, sizeof(uintptr_t) * 2)) {
        return;
    }

    const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(candidate);
    if (vft < kRdataStart || vft + sizeof(uintptr_t) > kRdataEnd) {
        return;
    }

    if (g_dataBusVtables.contains(vft)) {
        PatchDataBusIfNeeded(candidate);
        return;
    }

    if (g_refObjVtables.contains(vft)) {
        if (mem::IsMemoryReadable(candidate + g_refObjBlueprintOffset, sizeof(uintptr_t))) {
            const uintptr_t childBp = *reinterpret_cast<const uintptr_t*>(candidate + g_refObjBlueprintOffset);
            PatchDataBusIfNeeded(childBp);
        }
    }
}

void ScanEntityBusObjectForDataBus(uintptr_t entityBusAddr) {
    if (!IsPlausibleInstanceAddr(entityBusAddr) || !mem::IsMemoryReadable(entityBusAddr, 0x58)) {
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
    InspectCandidatePtr(ctx.rcx);
    InspectCandidatePtr(ctx.rdx);
    InspectCandidatePtr(ctx.r8);
    InspectCandidatePtr(ctx.r9);

    if (ctx.rsp != 0 && mem::IsMemoryReadable(ctx.rsp + 0x28, 0x28)) {
        for (size_t off = 0x28; off <= 0x48; off += sizeof(uintptr_t)) {
            InspectCandidatePtr(*reinterpret_cast<const uintptr_t*>(ctx.rsp + off));
        }
    }
}

void OnEntityFactoryInternalCreate(SafetyHookContext& ctx) {
    // rcx = EntityFactoryParams*
    const uintptr_t paramsAddr = ctx.rcx;
    if (!mem::IsMemoryReadable(paramsAddr, sizeof(fb::EntityFactoryParams))) {
        return;
    }
    const auto* params = reinterpret_cast<const fb::EntityFactoryParams*>(paramsAddr);
    if (params->data) {
        InspectCandidatePtr(reinterpret_cast<uintptr_t>(params->data));
    }
    if (params->base.entityBus) {
        ScanEntityBusObjectForDataBus(reinterpret_cast<uintptr_t>(params->base.entityBus));
    }
}

void OnEntityBusCreateFieldOverride(SafetyHookContext& ctx) {
    // rcx = EntityBus*, r8 = DataContainer*
    ScanEntityBusObjectForDataBus(ctx.rcx);
}

void InstallEntityBusConstructorHooks() {
    if (!mem::IsMemoryReadable(kEntityBusTextStart, kEntityBusTextEnd - kEntityBusTextStart)) {
        return;
    }

    std::unordered_set<uintptr_t> discoveredCtors;
    const auto* bytes = reinterpret_cast<const uint8_t*>(kEntityBusTextStart);
    const size_t len = kEntityBusTextEnd - kEntityBusTextStart;

    for (size_t i = 0; i + 7 <= len; ++i) {
        // Match REX.W LEA reg64, [rip + disp32]: (48 | 4C) 8D (mod=00, rm=101)
        const uint8_t rex = bytes[i];
        if ((rex != 0x48 && rex != 0x4C) || bytes[i + 1] != 0x8D || (bytes[i + 2] & 0xC7) != 0x05) {
            continue;
        }
        const uintptr_t insnAddr = kEntityBusTextStart + i;
        const int32_t disp = *reinterpret_cast<const int32_t*>(bytes + i + 3);
        const uintptr_t target = static_cast<uintptr_t>(static_cast<intptr_t>(insnAddr + 7) + disp);
        if (target < kEntityBusVtableStart || target >= kEntityBusVtableEnd) {
            continue;
        }

        DWORD64 imageBase = 0;
        RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(insnAddr, &imageBase, nullptr);
        if (!rf || imageBase != kExeBase) {
            continue;
        }
        const uintptr_t fnStart = imageBase + rf->BeginAddress;
        const uint32_t fnSize = rf->EndAddress - rf->BeginAddress;
        if (fnSize < 16 || (fnStart >= kEntityBusDtorStart && fnStart <= kEntityBusDtorEnd)) {
            continue;
        }
        discoveredCtors.insert(fnStart);
    }

    for (uintptr_t fnStart : discoveredCtors) {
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

    BuildReflectionCatalog();
    if (g_vtableToClassInfo.empty() || g_dataBusVtables.empty()) {
        log::Error("BlueprintPatcher: failed to build Frostbite reflection catalog; blueprint patching inactive.");
        return;
    }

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
