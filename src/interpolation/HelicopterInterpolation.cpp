// SPDX-License-Identifier: MIT
#include "interpolation/HelicopterInterpolation.h"

#include <windows.h>
#pragma warning(push, 0)
#include <Zydis.h>
#pragma warning(pop)

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/SideTable.h"
#include "frostbite/Types.h"

namespace ru::interp {

namespace {

// NFS14.exe v1.4.0.0 x64 section virtual address bounds (ImageBase 0x140000000).
constexpr uintptr_t kExeBase       = 0x140000000ULL;
constexpr uintptr_t kCodeBegin     = 0x140001000ULL;
constexpr uintptr_t kCodeEnd       = 0x1413A961CULL; // .text + ctr
constexpr uintptr_t kRdataBegin    = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd      = 0x1419F0000ULL;
constexpr uintptr_t kTypeInfoBegin = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;

// Known reference vtable for fb::ClientVehicleWeaponEntity (inherits ClientGameComponentEntity / SpatialEntity).
constexpr uintptr_t kClientVehicleWeaponEntityVtable = 0x141571330ULL;

// Expected shared base method addresses on Entity / SpatialEntity / ComponentEntity vtables.
constexpr uintptr_t kFnReturnFalse                    = 0x14030A0B0ULL;
constexpr uintptr_t kFnReturnTrue                     = 0x140759840ULL;
constexpr uintptr_t kFnEntityBase21                   = 0x14021DF50ULL;
constexpr uintptr_t kFnSpatialGetTransformLeafA       = 0x14044DB10ULL; // slot[23] leaf
constexpr uintptr_t kFnSpatialGetTransformLeafB       = 0x1403B15C0ULL; // slot[24] leaf
constexpr uintptr_t kFnComponentEntitySetTransform    = 0x1403B4940ULL; // slot[25] on ComponentEntity
constexpr uintptr_t kFnBaseOnFrameInterpolationUpdate = 0x1402BA9C0ULL;

// Verified NFS14.exe ComponentEntity vtable layout (.pdata + .rdata verified):
//   Entity          : slots [0..21]
//   SpatialEntity   : slots [22..25] (22=computeBoundingBox, 23 & 24=getTransform leaves, 25=setTransform)
//   ComponentEntity : slots [26..43]
constexpr size_t kSlotDeletingDtor                 = 8;  // +0x040: deleting dtor
constexpr size_t kSlotOnInit                       = 14; // +0x070: ComponentEntity::onInit (0x1402BD1F0)
constexpr size_t kSlotPostInit                     = 15; // +0x078: SpatialEntity::postInit (0x140257ED0)
constexpr size_t kSlotOnDeinit                     = 16; // +0x080: ComponentEntity::onDeinit (0x1403AD820)
constexpr size_t kSlotEntityBase21                 = 21; // +0x0A8: Entity base method (0x14021DF50)
constexpr size_t kSlotComputeBoundingBox           = 22; // +0x0B0: SpatialEntity::computeBoundingBox
constexpr size_t kSlotGetTransformA                = 23; // +0x0B8: SpatialEntity::getTransform overload A (0x14044DB10)
constexpr size_t kSlotGetTransformB                = 24; // +0x0C0: SpatialEntity::getTransform overload B (0x1403B15C0)
constexpr size_t kSlotSetTransform                 = 25; // +0x0C8: SpatialEntity::setTransform (0x1403B4940 / 0x14077F430)
constexpr size_t kSlotNeedPostPhysicsUpdate        = 34; // +0x110: needPostPhysicsUpdate (0x140759840)
constexpr size_t kSlotPostPhysicsUpdate            = 35; // +0x118: postPhysicsUpdate (0x1407807E0)
constexpr size_t kSlotNeedFrameInterpolationUpdate = 40; // +0x140: needFrameInterpolationUpdate (0x14030A0B0)
constexpr size_t kSlotOnFrameInterpolationUpdate   = 41; // +0x148: onFrameInterpolationUpdate (0x1402BA9C0)
constexpr size_t kMinRequiredVtableSlots           = 44;

// > 25m jump in a single 30 Hz physics tick (> 750 m/s) indicates spawn/recycle/teleport.
constexpr float kProjectileTeleportDistSq = 625.0f;

struct alignas(16) ProjectileInterpState {
    fb::LinearTransform currSimTransform{fb::LinearTransform::Identity};
    fb::Quat prevRot{};
    fb::Quat currRot{};
    fb::Vec3 prevPos{};
    fb::Vec3 currPos{};
    fb::uint lastTick    = 0;
    bool initialized     = false;
    bool hasSimTransform = false;
};

using DeletingDtorFn    = void*(__fastcall*)(void* self, uintptr_t flags);
using OnDeinitFn        = void(__fastcall*)(void* self, void* deinitInfo);
using EntityUpdateFn    = void(__fastcall*)(void* self, const fb::EntityUpdateInfo& info);
using GetTransformPtrFn = const fb::LinearTransform*(__fastcall*)(const void* self);
using GetTransformOutFn = void(__fastcall*)(const void* self, fb::LinearTransform& outTransform);
using SetTransformFn    = void(__fastcall*)(void* self, const fb::LinearTransform& inTransform);

DeletingDtorFn    g_origDeletingDtor  = nullptr;
OnDeinitFn        g_origOnDeinit      = nullptr;
EntityUpdateFn    g_origPostPhysics   = nullptr;
EntityUpdateFn    g_origFrameInterp   = nullptr;
GetTransformPtrFn g_verifiedGetPtrFn  = nullptr;
GetTransformOutFn g_verifiedGetOutFn  = nullptr;
SetTransformFn    g_verifiedSetVisual = nullptr;

ru::SideTable<void, ProjectileInterpState> g_projectileStates;

bool IsTextCodeAddr(uintptr_t addr) noexcept {
    return ru::mem::IsRangeWithin(addr, 8, kCodeBegin, kCodeEnd);
}

bool IsRdxFamilyReg(ZydisRegister reg) noexcept {
    return reg == ZYDIS_REGISTER_RDX || reg == ZYDIS_REGISTER_EDX ||
           reg == ZYDIS_REGISTER_DX  || reg == ZYDIS_REGISTER_DL  || reg == ZYDIS_REGISTER_DH;
}

bool IsRaxFamilyReg(ZydisRegister reg) noexcept {
    return reg == ZYDIS_REGISTER_RAX || reg == ZYDIS_REGISTER_EAX ||
           reg == ZYDIS_REGISTER_AX  || reg == ZYDIS_REGISTER_AL  || reg == ZYDIS_REGISTER_AH;
}

void FormatHexBytes(uintptr_t addr, size_t count, char* outBuf, size_t outSize) noexcept {
    if (outSize == 0) {
        return;
    }
    outBuf[0] = '\0';
    if (!ru::mem::IsMemoryReadable(addr, count)) {
        std::snprintf(outBuf, outSize, "<unreadable>");
        return;
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(addr);
    size_t pos = 0;
    for (size_t i = 0; i < count && pos + 4 < outSize; ++i) {
        const int written = std::snprintf(outBuf + pos, outSize - pos, "%s%02X", (i > 0 ? " " : ""), bytes[i]);
        if (written <= 0) {
            break;
        }
        pos += static_cast<size_t>(written);
    }
}

enum class LeafGetterKind {
    Unknown,
    ReturnsTransformPtrInRax, // const LinearTransform& getTransform() const (1-arg: rcx=self -> rax=&T)
    WritesTransformToRdxOut,  // void getTransform(LinearTransform& out) const (2-arg: rcx=self, rdx=&out)
};

LeafGetterKind ClassifySpatialLeafGetter(const ZydisDecoder& decoder, uintptr_t fnAddr) noexcept {
    if (!ru::mem::IsRangeWithin(fnAddr, 64, kCodeBegin, kCodeEnd) || !ru::mem::IsMemoryReadable(fnAddr, 64)) {
        return LeafGetterKind::Unknown;
    }

    bool rdxDefined  = false;
    bool rdxUsedAsIn = false;
    bool raxDefined  = false;
    bool writesMem   = false;
    bool writesViaRdx = false;
    bool writesOther = false;
    bool readsRcxMem = false;

    const auto* base = reinterpret_cast<const uint8_t*>(fnAddr);
    size_t offset = 0;

    for (int step = 0; step < 20 && offset < 64; ++step) {
        ZydisDecodedInstruction ix{};
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, base + offset, 64 - offset, &ix, ops))) {
            return LeafGetterKind::Unknown;
        }

        if (ix.mnemonic == ZYDIS_MNEMONIC_RET) {
            if (!writesMem && !rdxUsedAsIn && raxDefined && readsRcxMem) {
                return LeafGetterKind::ReturnsTransformPtrInRax;
            }
            if (writesMem && writesViaRdx && !writesOther && rdxUsedAsIn) {
                return LeafGetterKind::WritesTransformToRdxOut;
            }
            return LeafGetterKind::Unknown;
        }

        // Leaf getter must not call out or branch outside its tiny body.
        if (ix.meta.category == ZYDIS_CATEGORY_CALL ||
            ix.meta.category == ZYDIS_CATEGORY_COND_BR ||
            ix.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
            ix.meta.category == ZYDIS_CATEGORY_SYSCALL ||
            ix.meta.category == ZYDIS_CATEGORY_INTERRUPT) {
            return LeafGetterKind::Unknown;
        }

        bool writesRdxThisInsn = false;
        for (ZyanU8 i = 0; i < ix.operand_count_visible; ++i) {
            const ZydisDecodedOperand& op = ops[i];
            if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                if ((op.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0 &&
                    IsRdxFamilyReg(op.reg.value) && !rdxDefined) {
                    // `xor edx, edx` zeroes edx without reading input value.
                    if (!(ix.mnemonic == ZYDIS_MNEMONIC_XOR &&
                          ix.operand_count_visible >= 2 &&
                          ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                          ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                          ops[0].reg.value == ops[1].reg.value)) {
                        rdxUsedAsIn = true;
                    }
                }
                if ((op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0) {
                    if (IsRdxFamilyReg(op.reg.value)) {
                        writesRdxThisInsn = true;
                    }
                    if (IsRaxFamilyReg(op.reg.value)) {
                        raxDefined = true;
                    }
                }
            } else if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (IsRdxFamilyReg(op.mem.base) || IsRdxFamilyReg(op.mem.index)) {
                    if (!rdxDefined) {
                        rdxUsedAsIn = true;
                    }
                }
                if (op.mem.base == ZYDIS_REGISTER_RCX && (op.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0) {
                    readsRcxMem = true;
                }
                if ((op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0) {
                    writesMem = true;
                    if (op.mem.base == ZYDIS_REGISTER_RDX && !rdxDefined) {
                        writesViaRdx = true;
                    } else {
                        writesOther = true;
                    }
                }
            }
        }

        if (writesRdxThisInsn) {
            rdxDefined = true;
        }
        offset += ix.length;
    }

    return LeafGetterKind::Unknown;
}

bool VerifyComponentSetTransformAbi(const ZydisDecoder& decoder, uintptr_t fnAddr) noexcept {
    if (!ru::mem::IsRangeWithin(fnAddr, 64, kCodeBegin, kCodeEnd) || !ru::mem::IsMemoryReadable(fnAddr, 64)) {
        return false;
    }

    DWORD64 imageBase = 0;
    RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(fnAddr, &imageBase, nullptr);
    if (!rf || imageBase != kExeBase || (imageBase + rf->BeginAddress) != fnAddr) {
        return false;
    }

    bool rdxOverwritten = false;
    bool rdxReadAsInput = false;
    ZydisRegister rdxAlias = ZYDIS_REGISTER_NONE;

    const auto* base = reinterpret_cast<const uint8_t*>(fnAddr);
    size_t offset = 0;
    for (int step = 0; step < 24 && offset < 64; ++step) {
        ZydisDecodedInstruction ix{};
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, base + offset, 64 - offset, &ix, ops))) {
            return false;
        }
        if (ix.mnemonic == ZYDIS_MNEMONIC_RET) {
            break;
        }

        // Track `mov rbx/rsi/rdi/r12..r15, rdx` prologue save of `const LinearTransform&`.
        if (ix.mnemonic == ZYDIS_MNEMONIC_MOV &&
            ix.operand_count_visible >= 2 &&
            ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[1].reg.value == ZYDIS_REGISTER_RDX && !rdxOverwritten) {
            rdxAlias = ops[0].reg.value;
            rdxReadAsInput = true;
        }

        for (ZyanU8 i = 0; i < ix.operand_count_visible; ++i) {
            const ZydisDecodedOperand& op = ops[i];
            if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                const bool usesInputTransformPtr =
                    (!rdxOverwritten && op.mem.base == ZYDIS_REGISTER_RDX) ||
                    (rdxAlias != ZYDIS_REGISTER_NONE && op.mem.base == rdxAlias);
                if (usesInputTransformPtr) {
                    if ((op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0) {
                        // Must never write into const LinearTransform& input!
                        return false;
                    }
                    if ((op.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0) {
                        rdxReadAsInput = true;
                    }
                }
            } else if (op.type == ZYDIS_OPERAND_TYPE_REGISTER &&
                       (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0) {
                if (IsRdxFamilyReg(op.reg.value)) {
                    rdxOverwritten = true;
                } else if (op.reg.value == rdxAlias) {
                    rdxAlias = ZYDIS_REGISTER_NONE;
                }
            }
        }

        offset += ix.length;
    }

    return rdxReadAsInput;
}

bool VerifyAndResolveSpatialTransformAbi(uintptr_t fnSlot23, uintptr_t fnSlot24, uintptr_t fnCompSetT, uintptr_t fnProjSetT) {
    char hex23[64]{};
    char hex24[64]{};
    char hexComp25[64]{};
    char hexProj25[64]{};
    FormatHexBytes(fnSlot23, 16, hex23, sizeof(hex23));
    FormatHexBytes(fnSlot24, 16, hex24, sizeof(hex24));
    FormatHexBytes(fnCompSetT, 16, hexComp25, sizeof(hexComp25));
    FormatHexBytes(fnProjSetT, 16, hexProj25, sizeof(hexProj25));

    ru::log::Info(
        "HelicopterInterpolation ABI probe: slot23[0x%llX]={%s}, slot24[0x%llX]={%s}, "
        "compSetT[0x%llX]={%s}, projSetT[0x%llX]={%s}",
        static_cast<unsigned long long>(fnSlot23), hex23,
        static_cast<unsigned long long>(fnSlot24), hex24,
        static_cast<unsigned long long>(fnCompSetT), hexComp25,
        static_cast<unsigned long long>(fnProjSetT), hexProj25);

    ZydisDecoder decoder{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
        return false;
    }

    const LeafGetterKind kind23 = ClassifySpatialLeafGetter(decoder, fnSlot23);
    const LeafGetterKind kind24 = ClassifySpatialLeafGetter(decoder, fnSlot24);

    g_verifiedGetPtrFn = nullptr;
    g_verifiedGetOutFn = nullptr;

    if (kind23 == LeafGetterKind::ReturnsTransformPtrInRax) {
        g_verifiedGetPtrFn = reinterpret_cast<GetTransformPtrFn>(fnSlot23);
    } else if (kind24 == LeafGetterKind::ReturnsTransformPtrInRax) {
        g_verifiedGetPtrFn = reinterpret_cast<GetTransformPtrFn>(fnSlot24);
    }

    if (kind23 == LeafGetterKind::WritesTransformToRdxOut) {
        g_verifiedGetOutFn = reinterpret_cast<GetTransformOutFn>(fnSlot23);
    } else if (kind24 == LeafGetterKind::WritesTransformToRdxOut) {
        g_verifiedGetOutFn = reinterpret_cast<GetTransformOutFn>(fnSlot24);
    }

    if (!g_verifiedGetPtrFn && !g_verifiedGetOutFn) {
        ru::log::Warn(
            "HelicopterInterpolation: neither slot[23] nor slot[24] matched expected leaf getter ABI (k23=%d, k24=%d); skipping cleanly.",
            static_cast<int>(kind23),
            static_cast<int>(kind24));
        return false;
    }

    if (!VerifyComponentSetTransformAbi(decoder, fnCompSetT)) {
        ru::log::Warn("HelicopterInterpolation: ComponentEntity::setTransform @ 0x%llX failed Zydis const-RDX verification; skipping cleanly.",
                      static_cast<unsigned long long>(fnCompSetT));
        return false;
    }

    g_verifiedSetVisual = reinterpret_cast<SetTransformFn>(fnCompSetT);
    return true;
}

// Inspects a candidate vtable[0] (ITypedObject::getType) for the standard Frostbite 7-byte
// leaf stub: `48 8D 05 disp32 C3` (`lea rax, [rip + disp32]; ret`), resolving fb::TypeInfo*
// directly without invoking unknown code.
const fb::TypeInfo* TryResolveGetTypeLeaf(
    const ru::mem::ReadableRangeCache& cache,
    uintptr_t fnAddr) noexcept {
    if (!IsTextCodeAddr(fnAddr) || !cache.IsReadable(fnAddr, 8)) {
        return nullptr;
    }

    const auto* code = reinterpret_cast<const uint8_t*>(fnAddr);
    if (code[0] != 0x48 || code[1] != 0x8D || code[2] != 0x05 || code[7] != 0xC3) {
        return nullptr;
    }

    int32_t disp32 = 0;
    std::memcpy(&disp32, code + 3, sizeof(disp32));
    const uintptr_t typeInfoAddr = static_cast<uintptr_t>(
        static_cast<intptr_t>(fnAddr + 7) + static_cast<intptr_t>(disp32));

    if (!ru::mem::IsRangeWithin(typeInfoAddr, sizeof(fb::TypeInfo), kTypeInfoBegin, kTypeInfoEnd) ||
        !cache.IsReadable(typeInfoAddr, sizeof(fb::TypeInfo))) {
        return nullptr;
    }

    const auto* typeInfo = reinterpret_cast<const fb::TypeInfo*>(typeInfoAddr);
    const auto* infoData = typeInfo->getTypeInfoData();
    const auto infoAddr = reinterpret_cast<uintptr_t>(infoData);
    if (infoData == nullptr ||
        !ru::mem::IsRangeWithin(infoAddr, sizeof(fb::TypeInfo::TypeInfoData), kTypeInfoBegin, kTypeInfoEnd) ||
        !cache.IsReadable(infoAddr, sizeof(fb::TypeInfo::TypeInfoData))) {
        return nullptr;
    }

    const char* namePtr = infoData->name;
    const uintptr_t nameAddr = reinterpret_cast<uintptr_t>(namePtr);
    if (!ru::mem::IsRangeWithin(nameAddr, 64, kRdataBegin, kRdataEnd) ||
        !cache.IsReadable(nameAddr, 64)) {
        return nullptr;
    }

    return typeInfo;
}

struct DiscoveredHeliVtables {
    uintptr_t projectileEntityVtable = 0;
    uintptr_t attackHeliEntityVtable = 0;
};

void ScanRdataForHeliVtablesBody(
    const ru::mem::ReadableRangeCache* cache,
    DiscoveredHeliVtables* out) noexcept {
    for (uintptr_t slotAddr = kRdataBegin;
         ru::mem::IsRangeWithin(slotAddr, 2 * sizeof(uintptr_t), kRdataBegin, kRdataEnd);
         slotAddr += sizeof(uintptr_t)) {
        if (!cache->IsReadable(slotAddr, 2 * sizeof(uintptr_t))) {
            continue;
        }

        const uintptr_t fn0 = *reinterpret_cast<const uintptr_t*>(slotAddr);
        const uintptr_t fn1 = *reinterpret_cast<const uintptr_t*>(slotAddr + sizeof(uintptr_t));
        if (!IsTextCodeAddr(fn0) || !IsTextCodeAddr(fn1)) {
            continue;
        }

        const fb::TypeInfo* ti = TryResolveGetTypeLeaf(*cache, fn0);
        if (ti == nullptr) {
            continue;
        }

        const char* name = ti->getName();
        if (name == nullptr) {
            continue;
        }

        if (out->projectileEntityVtable == 0 &&
            std::strncmp(name, "ClientVehicleWeaponProjectileEntity", 64) == 0) {
            out->projectileEntityVtable = slotAddr;
        } else if (out->attackHeliEntityVtable == 0 &&
                   std::strncmp(name, "ClientAttackHeliEntity", 64) == 0) {
            out->attackHeliEntityVtable = slotAddr;
        }

        if (out->projectileEntityVtable != 0 && out->attackHeliEntityVtable != 0) {
            return;
        }
    }
}

bool ScanRdataForHeliVtablesSeh(
    const ru::mem::ReadableRangeCache* cache,
    DiscoveredHeliVtables* out) noexcept {
    __try {
        ScanRdataForHeliVtablesBody(cache, out);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

DiscoveredHeliVtables ScanRdataForHeliVtables() {
    DiscoveredHeliVtables out{};
    ru::mem::ReadableRangeCache cache;
    cache.Build(kExeBase, 0x1420BD000ULL);
    if (!ScanRdataForHeliVtablesSeh(&cache, &out)) {
        ru::log::Warn("HelicopterInterpolation: SEH caught exception during .rdata vtable scan.");
    }
    return out;
}

bool QuerySpatialTransform(const void* self, fb::LinearTransform& outTransform) {
    if (g_verifiedGetPtrFn != nullptr) {
        const fb::LinearTransform* ptr = g_verifiedGetPtrFn(self);
        const auto addr = reinterpret_cast<uintptr_t>(ptr);
        if (ptr != nullptr && addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL && (addr & 0xFULL) == 0) {
            outTransform = *ptr;
            return true;
        }
        return false;
    }
    if (g_verifiedGetOutFn != nullptr) {
        g_verifiedGetOutFn(self, outTransform);
        return true;
    }
    return false;
}

void WriteSpatialTransform(void* self, const fb::LinearTransform& inTransform) {
    if (g_verifiedSetVisual != nullptr) {
        g_verifiedSetVisual(self, inTransform);
    }
}

void ApplyProjectileVisualInterpolation(
    void* self,
    const ProjectileInterpState& st,
    float rawFactor) {
    const float t = fb::clamp(rawFactor, 0.0f, 1.0f);
    const fb::Vec interpPos = fb::VecLerp(st.prevPos, st.currPos, t);
    const fb::Quat interpRot = fb::slerp(st.prevRot, st.currRot, t);
    const fb::LinearTransform interpT(interpRot, fb::Vec3(interpPos));
    WriteSpatialTransform(self, interpT);
}

void* __fastcall hkDeletingDtor(void* self, uintptr_t flags) {
    g_projectileStates.Erase(self);
    return g_origDeletingDtor(self, flags);
}

void __fastcall hkOnDeinit(void* self, void* deinitInfo) {
    g_projectileStates.Erase(self);
    g_origOnDeinit(self, deinitInfo);
}

void __fastcall hkPostPhysicsUpdate(void* self, const fb::EntityUpdateInfo& info) {
    // Restore authoritative 30 Hz ComponentEntity transform immediately before simulation steps
    // in postPhysicsUpdate (slot[35] — slot[31] needPrePhysicsUpdate is natively false).
    if (const ProjectileInterpState* st = g_projectileStates.Find(self)) {
        if (st->hasSimTransform) {
            WriteSpatialTransform(self, st->currSimTransform);
        }
    }

    g_origPostPhysics(self, info);

    fb::LinearTransform simT(fb::LinearTransform::Identity);
    if (!QuerySpatialTransform(self, simT)) {
        return;
    }

    ProjectileInterpState& st = g_projectileStates.GetOrCreate(self);
    st.currSimTransform = simT;
    st.hasSimTransform  = true;

    const fb::Vec3 newPos = simT.trans;
    const fb::Quat newRot(simT);

    const bool snapNow = !st.initialized ||
                         (newPos.distanceSq(st.currPos) > kProjectileTeleportDistSq);

    if (snapNow) {
        st.prevPos     = newPos;
        st.currPos     = newPos;
        st.prevRot     = newRot;
        st.currRot     = newRot;
        st.lastTick    = info.currentTick;
        st.initialized = true;
    } else if (info.currentTick != st.lastTick || info.ticks > 0) {
        st.prevPos  = st.currPos;
        st.prevRot  = st.currRot;
        st.currPos  = newPos;
        st.currRot  = newRot;
        st.lastTick = info.currentTick;
    }

    ApplyProjectileVisualInterpolation(self, st, info.interpolationFactor);
}

void __fastcall hkOnFrameInterpolationUpdate(void* self, const fb::EntityUpdateInfo& info) {
    g_origFrameInterp(self, info);

    ProjectileInterpState* st = g_projectileStates.Find(self);
    if (st == nullptr || !st->initialized) {
        fb::LinearTransform simT(fb::LinearTransform::Identity);
        if (!QuerySpatialTransform(self, simT)) {
            return;
        }

        ProjectileInterpState& seeded = g_projectileStates.GetOrCreate(self);
        seeded.currSimTransform = simT;
        seeded.hasSimTransform  = true;
        seeded.prevPos          = simT.trans;
        seeded.currPos          = simT.trans;
        seeded.prevRot          = fb::Quat(simT);
        seeded.currRot          = seeded.prevRot;
        seeded.lastTick         = info.currentTick;
        seeded.initialized      = true;
        return;
    }

    ApplyProjectileVisualInterpolation(self, *st, info.interpolationFactor);
}

bool VerifyProjectileVtableSignature(uintptr_t projVtAddr) {
    const size_t byteSpan = kMinRequiredVtableSlots * sizeof(uintptr_t);
    if (!ru::mem::IsMemoryReadable(projVtAddr, byteSpan) ||
        !ru::mem::IsMemoryReadable(kClientVehicleWeaponEntityVtable, byteSpan)) {
        ru::log::Warn("HelicopterInterpolation: vtable memory range not readable (0x%llX).",
                      static_cast<unsigned long long>(projVtAddr));
        return false;
    }

    const auto* vt    = reinterpret_cast<const uintptr_t*>(projVtAddr);
    const auto* refVt = reinterpret_cast<const uintptr_t*>(kClientVehicleWeaponEntityVtable);

    const bool spatialAndUpdateMatch =
        (vt[kSlotEntityBase21] == kFnEntityBase21 && vt[kSlotEntityBase21] == refVt[kSlotEntityBase21]) &&
        (vt[kSlotGetTransformA] == kFnSpatialGetTransformLeafA && vt[kSlotGetTransformA] == refVt[kSlotGetTransformA]) &&
        (vt[kSlotGetTransformB] == kFnSpatialGetTransformLeafB && vt[kSlotGetTransformB] == refVt[kSlotGetTransformB]) &&
        (refVt[kSlotSetTransform] == kFnComponentEntitySetTransform) &&
        (vt[kSlotNeedPostPhysicsUpdate] == kFnReturnTrue && vt[kSlotNeedPostPhysicsUpdate] == refVt[kSlotNeedPostPhysicsUpdate]) &&
        (vt[kSlotNeedFrameInterpolationUpdate] == kFnReturnFalse && vt[kSlotNeedFrameInterpolationUpdate] == refVt[kSlotNeedFrameInterpolationUpdate]) &&
        (vt[kSlotOnFrameInterpolationUpdate] == kFnBaseOnFrameInterpolationUpdate && vt[kSlotOnFrameInterpolationUpdate] == refVt[kSlotOnFrameInterpolationUpdate]);

    const bool lifecycleSlotsExecutable =
        IsTextCodeAddr(vt[kSlotDeletingDtor]) &&
        IsTextCodeAddr(vt[kSlotOnInit]) &&
        IsTextCodeAddr(vt[kSlotPostInit]) &&
        IsTextCodeAddr(vt[kSlotOnDeinit]) &&
        IsTextCodeAddr(vt[kSlotComputeBoundingBox]) &&
        IsTextCodeAddr(vt[kSlotSetTransform]) &&
        IsTextCodeAddr(vt[kSlotPostPhysicsUpdate]);

    if (!spatialAndUpdateMatch || !lifecycleSlotsExecutable) {
        ru::log::Warn(
            "HelicopterInterpolation: ClientVehicleWeaponProjectileEntity vtable @ 0x%llX failed signature check "
            "(getA=0x%llX getB=0x%llX setT=0x%llX needFI=0x%llX onFI=0x%llX dtor=0x%llX deinit=0x%llX); skipping cleanly.",
            static_cast<unsigned long long>(projVtAddr),
            static_cast<unsigned long long>(vt[kSlotGetTransformA]),
            static_cast<unsigned long long>(vt[kSlotGetTransformB]),
            static_cast<unsigned long long>(vt[kSlotSetTransform]),
            static_cast<unsigned long long>(vt[kSlotNeedFrameInterpolationUpdate]),
            static_cast<unsigned long long>(vt[kSlotOnFrameInterpolationUpdate]),
            static_cast<unsigned long long>(vt[kSlotDeletingDtor]),
            static_cast<unsigned long long>(vt[kSlotOnDeinit]));
        return false;
    }

    return VerifyAndResolveSpatialTransformAbi(
        vt[kSlotGetTransformA],
        vt[kSlotGetTransformB],
        refVt[kSlotSetTransform],
        vt[kSlotSetTransform]);
}

} // namespace

void ApplyHelicopterInterpolation() {
    if (!ru::Config::Get().enableHelicoptersAndProjectiles) {
        ru::log::Info("HelicopterInterpolation: skipped (EnableHelicoptersAndProjectiles=false).");
        return;
    }

    const DiscoveredHeliVtables discovered = ScanRdataForHeliVtables();
    ru::log::Info(
        "HelicopterInterpolation: .rdata scan discovered ClientVehicleWeaponProjectileEntity vtable=0x%llX, "
        "ClientAttackHeliEntity vtable=0x%llX.",
        static_cast<unsigned long long>(discovered.projectileEntityVtable),
        static_cast<unsigned long long>(discovered.attackHeliEntityVtable));

    if (discovered.projectileEntityVtable == 0) {
        ru::log::Warn("HelicopterInterpolation: ClientVehicleWeaponProjectileEntity vtable not found; skipping.");
        return;
    }

    if (!VerifyProjectileVtableSignature(discovered.projectileEntityVtable)) {
        return;
    }

    const uintptr_t vtBase = discovered.projectileEntityVtable;

    const bool ok =
        ru::mem::PatchVtableSlot(
            vtBase + kSlotDeletingDtor * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkDeletingDtor),
            reinterpret_cast<void**>(&g_origDeletingDtor)) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotOnDeinit * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkOnDeinit),
            reinterpret_cast<void**>(&g_origOnDeinit)) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotPostPhysicsUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkPostPhysicsUpdate),
            reinterpret_cast<void**>(&g_origPostPhysics)) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotNeedFrameInterpolationUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(kFnReturnTrue),
            nullptr) &&
        ru::mem::PatchVtableSlot(
            vtBase + kSlotOnFrameInterpolationUpdate * sizeof(uintptr_t),
            reinterpret_cast<void*>(&hkOnFrameInterpolationUpdate),
            reinterpret_cast<void**>(&g_origFrameInterp));

    if (!ok) {
        ru::log::Error("HelicopterInterpolation: failed patching one or more vtable slots @ 0x%llX.",
                       static_cast<unsigned long long>(vtBase));
        return;
    }

    ru::log::Info(
        "HelicopterInterpolation: enabled Zydis-verified physics-isolated frame interpolation on "
        "ClientVehicleWeaponProjectileEntity @ 0x%llX (helicopters & pursuit-tech projectiles).",
        static_cast<unsigned long long>(vtBase));
}

} // namespace ru::interp
