// SPDX-License-Identifier: MIT
#include "core/Memory.h"
#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace ru::mem {
namespace {

constexpr uintptr_t kRivalsExpectedBase = 0x140000000ULL;
constexpr uint32_t kRivalsExpectedTimestamp = 0x52F0EC6FU;
constexpr uintptr_t kMaxRelJumpRange = 0x7FFF0000ULL;

// Known vtable stub addresses in NFS14.exe .text (confirmed via .rdata vtables):
// 0x140169F90 = empty virtual stub (`ret` -> 0xC3)
// 0x14030A0B0 = return-false virtual stub (`xor al, al; ret` -> 32 C0 C3)
constexpr uintptr_t kKnownRetStubAddr = 0x140169F90ULL;
constexpr uintptr_t kExecutionContextHookAddr = 0x14016860DULL;

std::string FormatHex(const uint8_t* bytes, size_t count) {
    std::string out;
    char buf[8];
    const size_t limit = std::min<size_t>(count, 16);
    for (size_t i = 0; i < limit; ++i) {
        std::snprintf(buf, sizeof(buf), "%s%02X", (i == 0 ? "" : " "), bytes[i]);
        out += buf;
    }
    if (count > limit) {
        out += " ...";
    }
    return out;
}

} // namespace

bool IsMemoryReadable(uintptr_t address, size_t size) {
    if (address == 0 || size == 0) {
        return false;
    }

    uintptr_t cur = address;
    const uintptr_t end = address + size;
    if (end < address) {
        return false;
    }

    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) {
            return false;
        }
        const DWORD prot = mbi.Protect & 0xFF;
        if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0) {
            return false;
        }
        const bool readable =
            prot == PAGE_READONLY ||
            prot == PAGE_READWRITE ||
            prot == PAGE_WRITECOPY ||
            prot == PAGE_EXECUTE_READ ||
            prot == PAGE_EXECUTE_READWRITE ||
            prot == PAGE_EXECUTE_WRITECOPY;
        if (!readable) {
            return false;
        }

        const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regionEnd <= cur) {
            return false;
        }
        cur = regionEnd;
    }

    return true;
}

void* AllocatePageNearAddress(void* targetAddr) {
    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);

    const uintptr_t granularity = sysInfo.dwAllocationGranularity ? sysInfo.dwAllocationGranularity : 0x10000ULL;
    const uintptr_t pageSize = sysInfo.dwPageSize ? sysInfo.dwPageSize : 0x1000ULL;
    const uintptr_t target = reinterpret_cast<uintptr_t>(targetAddr);
    const uintptr_t startAligned = target & ~(granularity - 1ULL);

    const uintptr_t minApp = reinterpret_cast<uintptr_t>(sysInfo.lpMinimumApplicationAddress);
    const uintptr_t maxApp = reinterpret_cast<uintptr_t>(sysInfo.lpMaximumApplicationAddress);

    // Properly clamp search window to the intersection of [target - 2GB, target + 2GB] and OS user VA bounds.
    const uintptr_t minAddr = std::max<uintptr_t>(target > kMaxRelJumpRange ? (target - kMaxRelJumpRange) : 0ULL, minApp);
    const uintptr_t maxAddr = std::min<uintptr_t>(
        (UINTPTR_MAX - kMaxRelJumpRange > target) ? (target + kMaxRelJumpRange) : maxApp,
        maxApp);

    for (uintptr_t step = granularity;; step += granularity) {
        bool triedAny = false;

        if (startAligned <= maxAddr && step <= (maxAddr - startAligned)) {
            const uintptr_t highCandidate = startAligned + step;
            triedAny = true;
            void* mem = VirtualAlloc(
                reinterpret_cast<void*>(highCandidate),
                pageSize,
                MEM_COMMIT | MEM_RESERVE,
                PAGE_EXECUTE_READWRITE);
            if (mem) {
                return mem;
            }
        }

        if (startAligned >= step) {
            const uintptr_t lowCandidate = startAligned - step;
            if (lowCandidate >= minAddr) {
                triedAny = true;
                void* mem = VirtualAlloc(
                    reinterpret_cast<void*>(lowCandidate),
                    pageSize,
                    MEM_COMMIT | MEM_RESERVE,
                    PAGE_EXECUTE_READWRITE);
                if (mem) {
                    return mem;
                }
            }
        }

        if (!triedAny) {
            break;
        }
    }

    log::Error("AllocatePageNearAddress failed for target 0x%llX", static_cast<unsigned long long>(target));
    return nullptr;
}

bool PatchBytes(uintptr_t address, const void* data, size_t size) {
    if (address == 0 || !data || size == 0) {
        return false;
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(address), size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        log::Error(
            "VirtualProtect failed at 0x%llX (size %zu, err=%lu)",
            static_cast<unsigned long long>(address),
            size,
            GetLastError());
        return false;
    }

    std::memcpy(reinterpret_cast<void*>(address), data, size);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), size);

    DWORD dummyProtect = 0;
    VirtualProtect(reinterpret_cast<void*>(address), size, oldProtect, &dummyProtect);
    return true;
}

bool PatchBytesVerified(
    uintptr_t address,
    const void* expected,
    const void* replacement,
    size_t size,
    const char* label) {
    const char* tag = label ? label : "unnamed";
    if (!IsMemoryReadable(address, size)) {
        log::Error("PatchBytesVerified [%s]: memory at 0x%llX is not readable", tag, static_cast<unsigned long long>(address));
        return false;
    }

    const auto* cur = reinterpret_cast<const uint8_t*>(address);
    if (expected && std::memcmp(cur, expected, size) == 0) {
        const bool ok = PatchBytes(address, replacement, size);
        if (ok) {
            log::Debug("Patched [%s] at 0x%llX (%zu bytes)", tag, static_cast<unsigned long long>(address), size);
        }
        return ok;
    }

    if (replacement && std::memcmp(cur, replacement, size) == 0) {
        log::Debug("PatchBytesVerified [%s] at 0x%llX already applied", tag, static_cast<unsigned long long>(address));
        return true;
    }

    const std::string actualHex = FormatHex(cur, size);
    const std::string expectedHex = expected ? FormatHex(static_cast<const uint8_t*>(expected), size) : "<any>";
    log::Warn(
        "PatchBytesVerified [%s] mismatch at 0x%llX: expected [%s], found [%s]",
        tag,
        static_cast<unsigned long long>(address),
        expectedHex.c_str(),
        actualHex.c_str());
    return false;
}

bool PatchVtableSlot(uintptr_t slotAddr, void* newFunc, void** outOrigFunc) {
    if (!IsMemoryReadable(slotAddr, sizeof(void*))) {
        log::Error("PatchVtableSlot: slot 0x%llX is not readable", static_cast<unsigned long long>(slotAddr));
        return false;
    }

    void* current = *reinterpret_cast<void* const*>(slotAddr);
    if (outOrigFunc && *outOrigFunc == nullptr && current != newFunc) {
        *outOrigFunc = current;
    }

    return PatchBytes(slotAddr, &newFunc, sizeof(void*));
}

bool IsMainExecutableRivalsX64() {
    HMODULE exeMod = GetModuleHandleW(nullptr);
    if (!exeMod) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(exeMod);
    if (base != kRivalsExpectedBase) {
        return false;
    }

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
        return false;
    }

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
        return false;
    }

    return nt->FileHeader.TimeDateStamp == kRivalsExpectedTimestamp;
}

bool IsExecutableUnpacked() {
    if (!IsMainExecutableRivalsX64()) {
        return false;
    }
    if (!IsMemoryReadable(kKnownRetStubAddr, 4) || !IsMemoryReadable(kExecutionContextHookAddr, 16)) {
        return false;
    }

    // 0x140169F90 is Frostbite's shared no-op virtual stub (`ret` = 0xC3) referenced across .rdata vtables.
    // On disk before Core/Activation64.dll decrypts .text, these addresses hold high-entropy ciphertext.
    const uint8_t retByte = *reinterpret_cast<const uint8_t*>(kKnownRetStubAddr);
    if (retByte != 0xC3) {
        return false;
    }

    // Double-check 0x14030A0B0 (`return false` virtual stub -> `xor al, al; ret` = 32 C0 C3 or 33 C0 C3).
    if (!IsMemoryReadable(0x14030A0B0ULL, 3)) {
        return false;
    }
    const auto* stubFalse = reinterpret_cast<const uint8_t*>(0x14030A0B0ULL);
    const bool validFalseStub =
        (stubFalse[0] == 0x32 && stubFalse[1] == 0xC0 && stubFalse[2] == 0xC3) ||
        (stubFalse[0] == 0x33 && stubFalse[1] == 0xC0 && stubFalse[2] == 0xC3);
    return validFalseStub;
}

} // namespace ru::mem
