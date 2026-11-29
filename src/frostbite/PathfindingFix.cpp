// SPDX-License-Identifier: MIT
#include "frostbite/PathfindingFix.h"

#include "core/Logger.h"
#include "core/Memory.h"

#include <windows.h>
#include <MinHook.h>
#pragma warning(push, 0)
#include <Zydis.h>
#pragma warning(pop)

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <vector>

namespace ru::pathfinding {
namespace {

// Verified BabelFlux NavPower (bfxSystem) & RacePathfinding addresses in NFS14.exe v1.4.0.0 x64:
// - 0x140A67310..0x140A675A5: RacePathfinding async command consumer on "AI Worker Thread"
//   - 0x140A67498: call 0x1410AD880 (bfxSystem::AddResource), return address 0x140A6749D
// - 0x1410AD880..0x1410AD933: bfxSystem::AddResource
//   - 0x1410AD8E9: call 0x1410AD940 (bfxResourceEntry::Load), return address 0x1410AD8EE
// - 0x1410AD940..0x1410ADA36: bfxResourceEntry::Load(entry /*RCX*/, space /*RDX*/, imagePtr /*R8*/, arg4 /*R9*/)
// - 0x1410ADA40..0x1410ADB91: bfxResourceImage::Parse -> leaf 0x1410C2492 (.bfx header reader)
// - 0x1410ADBA0..0x1410ADC4F: bfxSystem::RemoveResource
// - 0x141536F70: ClientRacePathfindingSystemEntity vtable (0x141536EF0) slot[16] (onDeinit = 0x1407DB190)
// - 0x141CE2570: fb::Thread descriptor for "AI Worker Thread" (+0x08 = tid, +0x0C = isRunning)
constexpr uintptr_t kAddrAiWorkerConsumer         = 0x140A67310ULL;
constexpr uintptr_t kAddrAiWorkerAddCall          = 0x140A67498ULL;
constexpr uintptr_t kAddrAiWorkerAddRet           = 0x140A6749DULL;

constexpr uintptr_t kAddrBfxAddResource           = 0x1410AD880ULL;
constexpr uintptr_t kLenBfxAddResource            = 0xB3ULL;
constexpr uintptr_t kAddrBfxAddLoadCall           = 0x1410AD8E9ULL;
constexpr uintptr_t kAddrBfxAddLoadRet            = 0x1410AD8EEULL;

constexpr uintptr_t kAddrBfxLoadResource          = 0x1410AD940ULL;
constexpr uintptr_t kAddrBfxParseResource         = 0x1410ADA40ULL;
constexpr uintptr_t kAddrBfxParseResourceEnd      = 0x1410ADB91ULL;
constexpr uintptr_t kAddrBfxRemoveResource        = 0x1410ADBA0ULL;
constexpr uintptr_t kLenBfxRemoveResource         = 0xAFULL;

constexpr uintptr_t kVtableSlotSystemEntityDeinit = 0x141536F70ULL;
constexpr uintptr_t kExpectedSystemEntityDeinit   = 0x1407DB190ULL;
constexpr uintptr_t kAddrAiWorkerThreadGlobal     = 0x141CE2570ULL;

// Frostbite streamed SuperBundle / ResourceCompartment virtual address arena:
constexpr uintptr_t kStreamedCompartmentStart     = 0x150000000ULL;
constexpr uintptr_t kStreamedCompartmentEnd       = 0x180000000ULL;

constexpr uintptr_t kMinValidUserAddr             = 0x10000ULL;
constexpr uintptr_t kMaxValidUserAddr             = 0x00007FFFFFFEFFFFULL;
constexpr uint32_t  kMaxBfxPayloadBytes           = 64U * 1024U * 1024U; // 64 MB upper sanity bound
constexpr size_t    kBfxHeaderBytes               = 0x18ULL;
constexpr size_t    kShadowAlignment              = 64ULL;

using FnBfxAddResource    = void*(__fastcall*)(void* rcx, void* rdx, void* r8, void* r9);
using FnBfxLoadResource   = uint64_t(__fastcall*)(void* resourceEntry, void* space, const void* imagePtr, void* arg4);
using FnBfxRemoveResource = uint64_t(__fastcall*)(void* rcx, void* rdx, void* r8, void* r9);
using FnEntityOnDeinit    = void(__fastcall*)(void* self, const void* deinitInfo);

FnBfxAddResource    g_origBfxAddResource    = nullptr;
FnBfxLoadResource   g_origBfxLoadResource   = nullptr;
FnBfxRemoveResource g_origBfxRemoveResource = nullptr;
FnEntityOnDeinit    g_origSystemOnDeinit    = nullptr;

enum class LoadReturnCheckKind : uint8_t {
    AssumeSucceeded,
    BoolAlNonZeroIsSuccess,
};

std::atomic<bool>   g_installed{false};
unsigned            g_addResourceArity    = 3;
unsigned            g_removeResourceArity = 3;
LoadReturnCheckKind g_loadCheckKind       = LoadReturnCheckKind::AssumeSucceeded;

// Readable static buffer; passing &g_unalignedAbortSentinel[1] (address & 3 == 1) triggers
// NavPower's built-in "Binary image must have at least four byte alignment. AddResource aborted."
// path so bfxSystem::AddResource frees its wrapper and unwinds natively without touching freed memory.
alignas(64) const uint8_t g_unalignedAbortSentinel[128]{};

struct ShadowBfxEntry {
    uintptr_t origImagePtr  = 0;
    uintptr_t resourceEntry = 0;
    uintptr_t retHandle     = 0;
    void*     shadowBuf     = nullptr;
    size_t    totalBytes    = 0;
};

struct ThreadLocalAddContext {
    bool      inAddResource = false;
    bool      loadInvoked   = false;
    bool      aborted       = false;
    uintptr_t origImagePtr  = 0;
    uintptr_t resourceEntry = 0;
    void*     shadowBuf     = nullptr;
    size_t    totalBytes    = 0;
    uint64_t  loadResult    = 0;
};

thread_local ThreadLocalAddContext g_tlsAddCtx{};

SRWLOCK g_shadowLock = SRWLOCK_INIT;
std::vector<ShadowBfxEntry> g_activeShadows;
std::array<uintptr_t, 64>   g_abortedRing{};
size_t                      g_abortedRingCursor = 0;
std::atomic<uint64_t>       g_skippedAddCount{0};
std::atomic<uint64_t>       g_skippedRemoveCount{0};

constexpr bool IsCanonicalUserPtr(uintptr_t addr) noexcept {
    return addr >= kMinValidUserAddr && addr <= kMaxValidUserAddr;
}

constexpr bool IsInStreamedCompartmentRange(uintptr_t addr) noexcept {
    return addr >= kStreamedCompartmentStart && addr < kStreamedCompartmentEnd;
}

// Zero-syscall SEH validation of a BabelFlux NavPower .bfx image:
// Header layout verified from sub_1410C2580 (0x1410C2580..0x1410C25A6):
//   +0x00: uint32_t endianFlag (0 = native little-endian, != 0 = big-endian byte-swapped)
//   +0x08: uint32_t payloadSize (byte-swapped when endianFlag != 0)
//   Total size = payloadSize + 0x18
bool SafeValidateBfxImageSeh(const void* rawPtr, size_t& outTotalBytes) noexcept {
    outTotalBytes = 0;
    const auto addr = reinterpret_cast<uintptr_t>(rawPtr);
    if (!IsCanonicalUserPtr(addr) || (addr & 0x3ULL) != 0) {
        return false;
    }

    __try {
        const uint32_t endianFlag = *reinterpret_cast<const volatile uint32_t*>(addr + 0x00ULL);
        uint32_t payloadSize      = *reinterpret_cast<const volatile uint32_t*>(addr + 0x08ULL);
        (void)*reinterpret_cast<const volatile uint8_t*>(addr + kBfxHeaderBytes - 1ULL);

        if (endianFlag != 0) {
            payloadSize = _byteswap_ulong(payloadSize);
        }
        if (payloadSize == 0 || payloadSize > kMaxBfxPayloadBytes) {
            return false;
        }

        const size_t totalBytes = static_cast<size_t>(payloadSize) + kBfxHeaderBytes;
        if (addr > kMaxValidUserAddr - totalBytes) {
            return false;
        }

        // Touch every 4 KB page across [addr, addr + totalBytes) plus the final byte.
        for (size_t off = 0; off < totalBytes; off += 0x1000ULL) {
            (void)*reinterpret_cast<const volatile uint8_t*>(addr + off);
        }
        (void)*reinterpret_cast<const volatile uint8_t*>(addr + totalBytes - 1ULL);

        outTotalBytes = totalBytes;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outTotalBytes = 0;
        return false;
    }
}

bool SafeCopyBytesSeh(void* dst, const void* src, size_t len) noexcept {
    if (!dst || !src || len == 0) {
        return false;
    }
    __try {
        std::memcpy(dst, src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeIsReadableRangeSeh(uintptr_t addr, size_t len) noexcept {
    if (!IsCanonicalUserPtr(addr) || len == 0 || addr > kMaxValidUserAddr - len) {
        return false;
    }
    __try {
        for (size_t off = 0; off < len; off += 0x1000ULL) {
            (void)*reinterpret_cast<const volatile uint8_t*>(addr + off);
        }
        (void)*reinterpret_cast<const volatile uint8_t*>(addr + len - 1ULL);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

size_t SafeReplaceQwordInStructSeh(
    void* structPtr,
    size_t qwordCount,
    uintptr_t expectedVal,
    uintptr_t replacementVal) noexcept {
    const auto base = reinterpret_cast<uintptr_t>(structPtr);
    if (!IsCanonicalUserPtr(base) || (base & 0x7ULL) != 0 || expectedVal == 0) {
        return 0;
    }

    size_t replaced = 0;
    __try {
        auto* slots = reinterpret_cast<uintptr_t*>(base);
        for (size_t i = 0; i < qwordCount; ++i) {
            if (slots[i] == expectedVal) {
                slots[i] = replacementVal;
                ++replaced;
            }
        }
        return replaced;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return replaced;
    }
}

bool SafeStructContainsQwordSeh(const void* structPtr, size_t qwordCount, uintptr_t targetVal) noexcept {
    const auto base = reinterpret_cast<uintptr_t>(structPtr);
    if (!IsCanonicalUserPtr(base) || (base & 0x7ULL) != 0 || targetVal == 0) {
        return false;
    }

    __try {
        const auto* slots = reinterpret_cast<const uintptr_t*>(base);
        for (size_t i = 0; i < qwordCount; ++i) {
            if (slots[i] == targetVal) {
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeIsAiWorkerRunningSeh() noexcept {
    __try {
        const uint32_t running = *reinterpret_cast<const volatile uint32_t*>(kAddrAiWorkerThreadGlobal + 0x0CULL);
        return running != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

bool InvokeOrigAddResourceSeh(void* rcx, void* rdx, void* r8, void* r9, void** outRet) noexcept {
    *outRet = nullptr;
    __try {
        *outRet = g_origBfxAddResource(rcx, rdx, r8, r9);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outRet = nullptr;
        return false;
    }
}

bool InvokeOrigRemoveResourceSeh(void* rcx, void* rdx, void* r8, void* r9, uint64_t* outRet) noexcept {
    *outRet = 0;
    __try {
        *outRet = g_origBfxRemoveResource(rcx, rdx, r8, r9);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outRet = 0;
        return false;
    }
}

int MapParamRegisterIndex(ZydisRegister reg) noexcept {
    switch (reg) {
    case ZYDIS_REGISTER_RCX:
    case ZYDIS_REGISTER_ECX:
    case ZYDIS_REGISTER_CX:
    case ZYDIS_REGISTER_CH:
    case ZYDIS_REGISTER_CL:
        return 0;
    case ZYDIS_REGISTER_RDX:
    case ZYDIS_REGISTER_EDX:
    case ZYDIS_REGISTER_DX:
    case ZYDIS_REGISTER_DH:
    case ZYDIS_REGISTER_DL:
        return 1;
    case ZYDIS_REGISTER_R8:
    case ZYDIS_REGISTER_R8D:
    case ZYDIS_REGISTER_R8W:
    case ZYDIS_REGISTER_R8B:
        return 2;
    case ZYDIS_REGISTER_R9:
    case ZYDIS_REGISTER_R9D:
    case ZYDIS_REGISTER_R9W:
    case ZYDIS_REGISTER_R9B:
        return 3;
    default:
        return -1;
    }
}

// Uses Zydis to determine how many x64 __fastcall integer parameter registers (RCX, RDX, R8, R9)
// are read before being written/clobbered in a function's entry block.
unsigned DetermineFastcallArityZydis(uintptr_t fnStart, size_t maxLen, unsigned fallbackArity) noexcept {
    ZydisDecoder decoder{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
        return fallbackArity;
    }

    unsigned readMask    = 0;
    unsigned writtenMask = 0;
    size_t offset        = 0;

    while (offset < maxLen) {
        ZydisDecodedInstruction ix{};
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(
                &decoder,
                reinterpret_cast<const uint8_t*>(fnStart + offset),
                maxLen - offset,
                &ix,
                ops))) {
            break;
        }

        const bool isZeroIdiom =
            (ix.mnemonic == ZYDIS_MNEMONIC_XOR || ix.mnemonic == ZYDIS_MNEMONIC_SUB) &&
            ix.operand_count_visible >= 2 &&
            ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[0].reg.value == ops[1].reg.value;

        if (!isZeroIdiom) {
            for (ZyanU8 k = 0; k < ix.operand_count; ++k) {
                const auto& op = ops[k];
                if (op.type == ZYDIS_OPERAND_TYPE_REGISTER && (op.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0) {
                    const int idx = MapParamRegisterIndex(op.reg.value);
                    if (idx >= 0 && (writtenMask & (1U << idx)) == 0) {
                        readMask |= (1U << idx);
                    }
                } else if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                    const int bIdx = MapParamRegisterIndex(op.mem.base);
                    if (bIdx >= 0 && (writtenMask & (1U << bIdx)) == 0) {
                        readMask |= (1U << bIdx);
                    }
                    const int iIdx = MapParamRegisterIndex(op.mem.index);
                    if (iIdx >= 0 && (writtenMask & (1U << iIdx)) == 0) {
                        readMask |= (1U << iIdx);
                    }
                }
            }
        }

        for (ZyanU8 k = 0; k < ix.operand_count; ++k) {
            const auto& op = ops[k];
            if (op.type == ZYDIS_OPERAND_TYPE_REGISTER && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0) {
                const int idx = MapParamRegisterIndex(op.reg.value);
                if (idx >= 0) {
                    writtenMask |= (1U << idx);
                }
            }
        }

        if (ix.meta.category == ZYDIS_CATEGORY_CALL ||
            ix.meta.category == ZYDIS_CATEGORY_RET ||
            ix.mnemonic == ZYDIS_MNEMONIC_JMP) {
            break;
        }

        offset += ix.length;
    }

    unsigned arity = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if ((readMask & (1U << i)) != 0) {
            arity = i + 1;
        }
    }
    return arity >= 1 ? arity : fallbackArity;
}

void FormatInsnAt(uintptr_t addr, char* outBuf, size_t outSize) noexcept {
    if (outSize == 0) {
        return;
    }
    ZydisDecoder decoder{};
    ZydisFormatter formatter{};
    ZydisDecodedInstruction ix{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
    if (ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64)) &&
        ZYAN_SUCCESS(ZydisFormatterInit(&formatter, ZYDIS_FORMATTER_STYLE_INTEL)) &&
        ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, reinterpret_cast<const void*>(addr), 16, &ix, ops)) &&
        ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &ix, ops, ix.operand_count_visible, outBuf, outSize, addr, nullptr))) {
        return;
    }
    std::snprintf(outBuf, outSize, "<decode-failed>");
}

bool VerifyRelativeCallTarget(uintptr_t callSiteAddr, uintptr_t expectedTarget) noexcept {
    const auto* bytes = reinterpret_cast<const uint8_t*>(callSiteAddr);
    if (bytes[0] != 0xE8) {
        return false;
    }
    int32_t relDisp = 0;
    std::memcpy(&relDisp, bytes + 1, sizeof(relDisp));
    const uintptr_t actualTarget = callSiteAddr + 5ULL + static_cast<intptr_t>(relDisp);
    return actualTarget == expectedTarget;
}

bool SafeStringStartsWithSeh(uintptr_t strAddr, const char* prefix) noexcept {
    if (!IsCanonicalUserPtr(strAddr) || !prefix) {
        return false;
    }
    __try {
        const auto* s = reinterpret_cast<const volatile char*>(strAddr);
        for (size_t i = 0; prefix[i] != '\0'; ++i) {
            if (s[i] != prefix[i]) {
                return false;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool DoesRegisterOverlapRax(ZydisRegister reg) noexcept {
    switch (reg) {
    case ZYDIS_REGISTER_RAX:
    case ZYDIS_REGISTER_EAX:
    case ZYDIS_REGISTER_AX:
    case ZYDIS_REGISTER_AH:
    case ZYDIS_REGISTER_AL:
        return true;
    default:
        return false;
    }
}

bool DoesParseAlignmentAbortZeroAlZydis(uintptr_t fnStart, uintptr_t fnEnd) noexcept {
    static constexpr char kAlignAbortPrefix[] = "Binary image must have at least four byte alignment";
    ZydisDecoder decoder{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
        return false;
    }

    uintptr_t scanAddr = fnStart;
    while (scanAddr < fnEnd) {
        ZydisDecodedInstruction ix{};
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(
                &decoder,
                reinterpret_cast<const void*>(scanAddr),
                fnEnd - scanAddr,
                &ix,
                ops))) {
            break;
        }

        uintptr_t abortTraceStart = 0;
        if (ix.mnemonic == ZYDIS_MNEMONIC_LEA &&
            ix.operand_count_visible >= 2 &&
            ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            ops[1].mem.base == ZYDIS_REGISTER_RIP) {
            ZyanU64 targetAddr = 0;
            if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&ix, &ops[1], scanAddr, &targetAddr)) &&
                SafeStringStartsWithSeh(static_cast<uintptr_t>(targetAddr), kAlignAbortPrefix)) {
                abortTraceStart = scanAddr + ix.length;
            }
        }

        if (abortTraceStart != 0) {
            bool zeroedAl = false;
            uintptr_t cur = abortTraceStart;
            for (unsigned step = 0; step < 32 && cur >= fnStart && cur < fnEnd; ++step) {
                ZydisDecodedInstruction tIx{};
                ZydisDecodedOperand tOps[ZYDIS_MAX_OPERAND_COUNT]{};
                if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(
                        &decoder,
                        reinterpret_cast<const void*>(cur),
                        fnEnd - cur,
                        &tIx,
                        tOps))) {
                    break;
                }

                const bool isZeroRaxOrAl =
                    tIx.mnemonic == ZYDIS_MNEMONIC_XOR &&
                    tIx.operand_count_visible >= 2 &&
                    tOps[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    tOps[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    tOps[0].reg.value == tOps[1].reg.value &&
                    (tOps[0].reg.value == ZYDIS_REGISTER_EAX ||
                     tOps[0].reg.value == ZYDIS_REGISTER_AL ||
                     tOps[0].reg.value == ZYDIS_REGISTER_RAX);

                if (isZeroRaxOrAl) {
                    zeroedAl = true;
                } else if (tIx.meta.category == ZYDIS_CATEGORY_CALL) {
                    zeroedAl = false;
                } else {
                    for (ZyanU8 k = 0; k < tIx.operand_count; ++k) {
                        if (tOps[k].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                            (tOps[k].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 &&
                            DoesRegisterOverlapRax(tOps[k].reg.value)) {
                            zeroedAl = false;
                        }
                    }
                }

                if (tIx.meta.category == ZYDIS_CATEGORY_RET) {
                    return zeroedAl;
                }
                if (tIx.mnemonic == ZYDIS_MNEMONIC_JMP &&
                    tIx.operand_count_visible >= 1 &&
                    tOps[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                    ZyanU64 jmpTarget = 0;
                    if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&tIx, &tOps[0], cur, &jmpTarget)) &&
                        jmpTarget >= fnStart && jmpTarget < fnEnd) {
                        cur = static_cast<uintptr_t>(jmpTarget);
                        continue;
                    }
                    break;
                }
                if (tIx.meta.category == ZYDIS_CATEGORY_COND_BR ||
                    tIx.mnemonic == ZYDIS_MNEMONIC_JMP) {
                    break;
                }

                cur += tIx.length;
            }
            return false;
        }

        scanAddr += ix.length;
    }
    return false;
}

void InspectReturnCheckZydis(uintptr_t retCheckAddr) noexcept {
    g_loadCheckKind = LoadReturnCheckKind::AssumeSucceeded;

    ZydisDecoder decoder{};
    if (!ZYAN_SUCCESS(ZydisDecoderInit(&decoder, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64))) {
        return;
    }

    ZydisDecodedInstruction ix1{};
    ZydisDecodedOperand ops1[ZYDIS_MAX_OPERAND_COUNT]{};
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, reinterpret_cast<const void*>(retCheckAddr), 16, &ix1, ops1))) {
        return;
    }

    ZydisDecodedInstruction ix2{};
    ZydisDecodedOperand ops2[ZYDIS_MAX_OPERAND_COUNT]{};
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, reinterpret_cast<const void*>(retCheckAddr + ix1.length), 16, &ix2, ops2))) {
        return;
    }

    const bool isTestAlAl =
        ix1.mnemonic == ZYDIS_MNEMONIC_TEST &&
        ix1.operand_count_visible >= 2 &&
        ops1[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        ops1[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        ops1[0].reg.value == ZYDIS_REGISTER_AL &&
        ops1[1].reg.value == ZYDIS_REGISTER_AL;

    if (isTestAlAl &&
        ix2.mnemonic == ZYDIS_MNEMONIC_JZ &&
        DoesParseAlignmentAbortZeroAlZydis(kAddrBfxParseResource, kAddrBfxParseResourceEnd)) {
        g_loadCheckKind = LoadReturnCheckKind::BoolAlNonZeroIsSuccess;
    }
}

bool DidBfxLoadSucceed(uint64_t loadRes) noexcept {
    if (g_loadCheckKind == LoadReturnCheckKind::BoolAlNonZeroIsSuccess) {
        return (loadRes & 0xFFULL) != 0;
    }
    return true;
}

void RecordAbortedImageLocked(uintptr_t origImagePtr) noexcept {
    if (origImagePtr == 0) {
        return;
    }
    g_abortedRing[g_abortedRingCursor % g_abortedRing.size()] = origImagePtr;
    ++g_abortedRingCursor;
}

bool WasRecentlyAbortedLocked(uintptr_t addr) noexcept {
    if (addr == 0) {
        return false;
    }
    for (uintptr_t entry : g_abortedRing) {
        if (entry == addr) {
            return true;
        }
    }
    return false;
}

uint64_t __fastcall Hooked_BfxLoadResource(
    void* resourceEntry,
    void* space,
    const void* imagePtr,
    void* arg4) {
    const auto origAddr = reinterpret_cast<uintptr_t>(imagePtr);
    size_t totalBytes   = 0;

    if (!SafeValidateBfxImageSeh(imagePtr, totalBytes)) {
        const uint64_t count = g_skippedAddCount.fetch_add(1, std::memory_order_relaxed) + 1;
        log::Warn(
            "PathfindingFix: rejected stale/unmapped NavMesh .bfx image %p in bfxResourceEntry::Load (entry=%p, skippedAdd=#%llu).",
            imagePtr,
            resourceEntry,
            static_cast<unsigned long long>(count));

        if (g_tlsAddCtx.inAddResource) {
            g_tlsAddCtx.loadInvoked   = true;
            g_tlsAddCtx.aborted       = true;
            g_tlsAddCtx.origImagePtr  = origAddr;
            g_tlsAddCtx.resourceEntry = reinterpret_cast<uintptr_t>(resourceEntry);
        } else {
            AcquireSRWLockExclusive(&g_shadowLock);
            RecordAbortedImageLocked(origAddr);
            ReleaseSRWLockExclusive(&g_shadowLock);
        }

        // Route through NavPower's built-in 4-byte-alignment check so AddResource aborts and frees
        // resourceEntry cleanly via bfxSystem's own allocator without dereferencing imagePtr.
        return g_origBfxLoadResource(resourceEntry, space, &g_unalignedAbortSentinel[1], arg4);
    }

    // Allocate a 64-byte-aligned heap shadow copy outside Frostbite's [0x150000000..0x180000000]
    // streamed compartment arena. NavPower relocates .bfx NavGraphs in-place and holds pointers
    // into the image until RemoveResource runs on AI Worker Thread; keeping our own copy prevents
    // dangling NavGraph pointers when high-FPS rendering VirtualFrees a compartment early.
    void* shadowBuf = _aligned_malloc(totalBytes, kShadowAlignment);
    if (!shadowBuf || !SafeCopyBytesSeh(shadowBuf, imagePtr, totalBytes)) {
        if (shadowBuf) {
            _aligned_free(shadowBuf);
            shadowBuf = nullptr;
        }

        const uint64_t count = g_skippedAddCount.fetch_add(1, std::memory_order_relaxed) + 1;
        log::Warn(
            "PathfindingFix: NavMesh .bfx image %p (%zu bytes) became unreadable during copy; aborting AddResource cleanly (#%llu).",
            imagePtr,
            totalBytes,
            static_cast<unsigned long long>(count));

        if (g_tlsAddCtx.inAddResource) {
            g_tlsAddCtx.loadInvoked   = true;
            g_tlsAddCtx.aborted       = true;
            g_tlsAddCtx.origImagePtr  = origAddr;
            g_tlsAddCtx.resourceEntry = reinterpret_cast<uintptr_t>(resourceEntry);
        } else {
            AcquireSRWLockExclusive(&g_shadowLock);
            RecordAbortedImageLocked(origAddr);
            ReleaseSRWLockExclusive(&g_shadowLock);
        }

        return g_origBfxLoadResource(resourceEntry, space, &g_unalignedAbortSentinel[1], arg4);
    }

    // If bfxResourceEntry ctor (0x1410AD830) cached origImagePtr inside resourceEntry prior to Load,
    // update that field to shadowBuf as well so all internal entry pointers remain self-consistent.
    SafeReplaceQwordInStructSeh(
        resourceEntry,
        8,
        origAddr,
        reinterpret_cast<uintptr_t>(shadowBuf));

    const uint64_t loadRes = g_origBfxLoadResource(resourceEntry, space, shadowBuf, arg4);

    if (g_tlsAddCtx.inAddResource) {
        g_tlsAddCtx.loadInvoked   = true;
        g_tlsAddCtx.aborted       = false;
        g_tlsAddCtx.origImagePtr  = origAddr;
        g_tlsAddCtx.resourceEntry = reinterpret_cast<uintptr_t>(resourceEntry);
        g_tlsAddCtx.shadowBuf     = shadowBuf;
        g_tlsAddCtx.totalBytes    = totalBytes;
        g_tlsAddCtx.loadResult    = loadRes;
    } else {
        if (!DidBfxLoadSucceed(loadRes)) {
            _aligned_free(shadowBuf);
        } else {
            AcquireSRWLockExclusive(&g_shadowLock);
            g_activeShadows.push_back(ShadowBfxEntry{
                origAddr,
                reinterpret_cast<uintptr_t>(resourceEntry),
                reinterpret_cast<uintptr_t>(resourceEntry),
                shadowBuf,
                totalBytes,
            });
            ReleaseSRWLockExclusive(&g_shadowLock);
        }
    }

    return loadRes;
}

void* __fastcall Hooked_BfxAddResource(void* rcx, void* rdx, void* r8, void* r9) {
    const ThreadLocalAddContext prevCtx = g_tlsAddCtx;
    g_tlsAddCtx = ThreadLocalAddContext{};
    g_tlsAddCtx.inAddResource = true;

    void* retHandle = nullptr;
    const bool ok = InvokeOrigAddResourceSeh(rcx, rdx, r8, r9, &retHandle);

    const ThreadLocalAddContext curCtx = g_tlsAddCtx;
    g_tlsAddCtx = prevCtx;

    if (!ok) {
        log::Warn("PathfindingFix: caught exception inside bfxSystem::AddResource; recovered cleanly.");
        if (curCtx.shadowBuf) {
            _aligned_free(curCtx.shadowBuf);
        }
        AcquireSRWLockExclusive(&g_shadowLock);
        RecordAbortedImageLocked(curCtx.origImagePtr);
        ReleaseSRWLockExclusive(&g_shadowLock);
        return nullptr;
    }

    if (curCtx.aborted) {
        if (curCtx.shadowBuf) {
            _aligned_free(curCtx.shadowBuf);
        }
        AcquireSRWLockExclusive(&g_shadowLock);
        RecordAbortedImageLocked(curCtx.origImagePtr);
        ReleaseSRWLockExclusive(&g_shadowLock);
        return retHandle;
    }

    if (curCtx.shadowBuf != nullptr) {
        if (!DidBfxLoadSucceed(curCtx.loadResult)) {
            // bfxResourceImage::Parse rejected the image (bad checksum/duplicate/etc.) and
            // bfxSystem::AddResource already freed resourceEntry; free our shadow clone immediately.
            _aligned_free(curCtx.shadowBuf);
            AcquireSRWLockExclusive(&g_shadowLock);
            RecordAbortedImageLocked(curCtx.origImagePtr);
            ReleaseSRWLockExclusive(&g_shadowLock);
        } else {
            AcquireSRWLockExclusive(&g_shadowLock);
            g_activeShadows.push_back(ShadowBfxEntry{
                curCtx.origImagePtr,
                curCtx.resourceEntry,
                reinterpret_cast<uintptr_t>(retHandle),
                curCtx.shadowBuf,
                curCtx.totalBytes,
            });
            ReleaseSRWLockExclusive(&g_shadowLock);
        }
    }

    return retHandle;
}

uint64_t __fastcall Hooked_BfxRemoveResource(void* rcx, void* rdx, void* r8, void* r9) {
    void* args[4] = { rcx, rdx, r8, r9 };
    const unsigned arity = (g_removeResourceArity <= 4) ? g_removeResourceArity : 3;

    void* shadowToFree      = nullptr;
    void* patchedStruct     = nullptr;
    uintptr_t restoredOrig  = 0;
    uintptr_t matchedOrig   = 0;
    bool matchedActiveEntry = false;
    bool skipUnmappedAbort  = false;
    uintptr_t skippedAddr   = 0;

    AcquireSRWLockExclusive(&g_shadowLock);

    // 1. Direct register match against active shadow entries (FIFO order handles recycled compartment VAs).
    for (size_t idx = 0; idx < g_activeShadows.size(); ++idx) {
        const ShadowBfxEntry& entry = g_activeShadows[idx];
        const auto shadowAddr       = reinterpret_cast<uintptr_t>(entry.shadowBuf);

        bool hit = false;
        for (unsigned p = 1; p < arity; ++p) {
            const auto val = reinterpret_cast<uintptr_t>(args[p]);
            if (val == 0) {
                continue;
            }
            if (val == entry.origImagePtr) {
                args[p] = entry.shadowBuf;
                hit = true;
            } else if (val == shadowAddr ||
                       val == entry.resourceEntry ||
                       (IsCanonicalUserPtr(entry.retHandle) && val == entry.retHandle)) {
                hit = true;
            }
        }

        if (hit) {
            shadowToFree       = entry.shadowBuf;
            matchedOrig        = entry.origImagePtr;
            matchedActiveEntry = true;
            g_activeShadows.erase(g_activeShadows.begin() + static_cast<std::ptrdiff_t>(idx));
            break;
        }
    }

    // 2. Indirect struct match (in case RemoveResource receives a command/spec struct pointer).
    if (!matchedActiveEntry) {
        for (unsigned p = 1; p < arity && !matchedActiveEntry; ++p) {
            void* candStruct = args[p];
            const auto candAddr = reinterpret_cast<uintptr_t>(candStruct);
            if (!IsCanonicalUserPtr(candAddr) || IsInStreamedCompartmentRange(candAddr)) {
                continue;
            }
            for (size_t idx = 0; idx < g_activeShadows.size(); ++idx) {
                const ShadowBfxEntry& entry = g_activeShadows[idx];
                const auto shadowAddr       = reinterpret_cast<uintptr_t>(entry.shadowBuf);

                if (SafeReplaceQwordInStructSeh(candStruct, 8, entry.origImagePtr, shadowAddr) > 0) {
                    patchedStruct      = candStruct;
                    restoredOrig       = entry.origImagePtr;
                    matchedOrig        = entry.origImagePtr;
                    shadowToFree       = entry.shadowBuf;
                    matchedActiveEntry = true;
                    g_activeShadows.erase(g_activeShadows.begin() + static_cast<std::ptrdiff_t>(idx));
                    break;
                }
                if (SafeStructContainsQwordSeh(candStruct, 8, shadowAddr) ||
                    SafeStructContainsQwordSeh(candStruct, 8, entry.resourceEntry)) {
                    matchedOrig        = entry.origImagePtr;
                    shadowToFree       = entry.shadowBuf;
                    matchedActiveEntry = true;
                    g_activeShadows.erase(g_activeShadows.begin() + static_cast<std::ptrdiff_t>(idx));
                    break;
                }
            }
        }
    }

    // 3. Paired RemoveResource for an AddResource that was aborted (or already VirtualFree'd):
    if (!matchedActiveEntry) {
        const unsigned lastParamIdx = (arity >= 2) ? (arity - 1) : 1;
        const auto lastParamVal     = reinterpret_cast<uintptr_t>(args[lastParamIdx]);
        if (arity <= 3 && lastParamVal == 0) {
            skipUnmappedAbort = true;
            skippedAddr       = 0;
        } else {
            for (unsigned p = 1; p < arity; ++p) {
                const auto val = reinterpret_cast<uintptr_t>(args[p]);
                if (val == 0) {
                    continue;
                }
                if (WasRecentlyAbortedLocked(val) ||
                    (IsInStreamedCompartmentRange(val) && !SafeIsReadableRangeSeh(val, kBfxHeaderBytes))) {
                    skipUnmappedAbort = true;
                    skippedAddr       = val;
                    break;
                }
            }
        }
    }

    ReleaseSRWLockExclusive(&g_shadowLock);

    if (skipUnmappedAbort) {
        const uint64_t count = g_skippedRemoveCount.fetch_add(1, std::memory_order_relaxed) + 1;
        log::Warn(
            "PathfindingFix: skipped paired RemoveResource for aborted/unmapped NavMesh (%p, skippedRemove=#%llu).",
            reinterpret_cast<const void*>(skippedAddr),
            static_cast<unsigned long long>(count));
        return 0;
    }

    uint64_t ret = 0;
    const bool ok = InvokeOrigRemoveResourceSeh(args[0], args[1], args[2], args[3], &ret);

    if (patchedStruct && restoredOrig != 0 && shadowToFree != nullptr) {
        SafeReplaceQwordInStructSeh(
            patchedStruct,
            8,
            reinterpret_cast<uintptr_t>(shadowToFree),
            restoredOrig);
    }

    if (!ok) {
        log::Warn(
            "PathfindingFix: caught exception inside bfxSystem::RemoveResource (orig=%p); recovered cleanly.",
            reinterpret_cast<const void*>(matchedOrig));
    }

    // Free shadow .bfx memory ONLY after bfxSystem::RemoveResource has completely unlinked it.
    if (shadowToFree) {
        _aligned_free(shadowToFree);
    }

    return ret;
}

void __fastcall Hooked_SystemEntityOnDeinit(void* self, const void* deinitInfo) {
    if (g_origSystemOnDeinit) {
        g_origSystemOnDeinit(self, deinitInfo);
    }

    // Once ClientRacePathfindingSystemEntity::onDeinit has stopped "AI Worker Thread", reclaim any
    // residual shadow buffers that Frostbite tore down globally via space destruction.
    if (!SafeIsAiWorkerRunningSeh()) {
        std::vector<void*> toFree;
        AcquireSRWLockExclusive(&g_shadowLock);
        toFree.reserve(g_activeShadows.size());
        for (const ShadowBfxEntry& e : g_activeShadows) {
            if (e.shadowBuf) {
                toFree.push_back(e.shadowBuf);
            }
        }
        g_activeShadows.clear();
        g_abortedRing.fill(0);
        ReleaseSRWLockExclusive(&g_shadowLock);

        for (void* buf : toFree) {
            _aligned_free(buf);
        }
    }
}

} // namespace

void InstallPathfindingFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!mem::IsMemoryReadable(kAddrBfxAddResource, 0x400) ||
        !mem::IsMemoryReadable(kAddrAiWorkerConsumer, 0x2A0)) {
        log::Error("PathfindingFix: NavPower / RacePathfinding code pages are not readable.");
        return;
    }

    if (!VerifyRelativeCallTarget(kAddrAiWorkerAddCall, kAddrBfxAddResource) ||
        !VerifyRelativeCallTarget(kAddrBfxAddLoadCall, kAddrBfxLoadResource)) {
        log::Warn(
            "PathfindingFix: call-site verification failed (0x%llX -> 0x%llX, 0x%llX -> 0x%llX); skipping hook.",
            static_cast<unsigned long long>(kAddrAiWorkerAddCall),
            static_cast<unsigned long long>(kAddrBfxAddResource),
            static_cast<unsigned long long>(kAddrBfxAddLoadCall),
            static_cast<unsigned long long>(kAddrBfxLoadResource));
        return;
    }

    g_addResourceArity    = DetermineFastcallArityZydis(kAddrBfxAddResource, kLenBfxAddResource, 3);
    g_removeResourceArity = DetermineFastcallArityZydis(kAddrBfxRemoveResource, kLenBfxRemoveResource, 3);
    InspectReturnCheckZydis(kAddrBfxAddLoadRet);

    char postAddInsn[96]{};
    char postLoadInsn[96]{};
    FormatInsnAt(kAddrAiWorkerAddRet, postAddInsn, sizeof(postAddInsn));
    FormatInsnAt(kAddrBfxAddLoadRet, postLoadInsn, sizeof(postLoadInsn));

    AcquireSRWLockExclusive(&g_shadowLock);
    g_activeShadows.reserve(32);
    ReleaseSRWLockExclusive(&g_shadowLock);

    const MH_STATUS stLoad = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrBfxLoadResource),
        reinterpret_cast<LPVOID>(&Hooked_BfxLoadResource),
        reinterpret_cast<LPVOID*>(&g_origBfxLoadResource));
    const MH_STATUS stAdd = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrBfxAddResource),
        reinterpret_cast<LPVOID>(&Hooked_BfxAddResource),
        reinterpret_cast<LPVOID*>(&g_origBfxAddResource));
    const MH_STATUS stRemove = MH_CreateHook(
        reinterpret_cast<LPVOID>(kAddrBfxRemoveResource),
        reinterpret_cast<LPVOID>(&Hooked_BfxRemoveResource),
        reinterpret_cast<LPVOID*>(&g_origBfxRemoveResource));

    if (stLoad != MH_OK || stAdd != MH_OK || stRemove != MH_OK) {
        log::Error(
            "PathfindingFix: MH_CreateHook failed (Load=%d, Add=%d, Remove=%d).",
            static_cast<int>(stLoad),
            static_cast<int>(stAdd),
            static_cast<int>(stRemove));
        return;
    }

    MH_EnableHook(reinterpret_cast<LPVOID>(kAddrBfxLoadResource));
    MH_EnableHook(reinterpret_cast<LPVOID>(kAddrBfxAddResource));
    MH_EnableHook(reinterpret_cast<LPVOID>(kAddrBfxRemoveResource));

    if (mem::IsMemoryReadable(kVtableSlotSystemEntityDeinit, sizeof(void*))) {
        const uintptr_t curSlot = *reinterpret_cast<const uintptr_t*>(kVtableSlotSystemEntityDeinit);
        if (curSlot == kExpectedSystemEntityDeinit) {
            void* orig = nullptr;
            if (mem::PatchVtableSlot(
                    kVtableSlotSystemEntityDeinit,
                    reinterpret_cast<void*>(&Hooked_SystemEntityOnDeinit),
                    &orig)) {
                g_origSystemOnDeinit = reinterpret_cast<FnEntityOnDeinit>(orig);
            }
        }
    }

    log::Info(
        "PathfindingFix: installed NavPower .bfx shadow-lifetime & SEH hooks (AddArity=%u, RemoveArity=%u, LoadCheck=%s, postLoad={%s}, postAdd={%s}).",
        g_addResourceArity,
        g_removeResourceArity,
        (g_loadCheckKind == LoadReturnCheckKind::BoolAlNonZeroIsSuccess) ? "BoolAlNonZero" : "AssumeSucceeded",
        postLoadInsn,
        postAddInsn);
}

} // namespace ru::pathfinding
