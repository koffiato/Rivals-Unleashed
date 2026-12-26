// SPDX-License-Identifier: MIT
#include "core/Memory.h"
#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

namespace ru::mem {
namespace {

constexpr uintptr_t kRivalsExpectedBase = 0x140000000ULL;
constexpr uint32_t kRivalsExpectedTimestamp = 0x52F0EC6FU;

struct CiphertextProbe {
    uintptr_t address;
    uint8_t diskBytes[16];
};

// Exact on-disk encrypted bytes verified from NFS14.exe v1.4.0.0 x64 (TimeDateStamp = 0x52F0EC6F)
// across .text, typeinfo, and fieldinf. Core/Activation64.dll decrypts these sections in memory
// before transferring control to __tmainCRTStartup.
constexpr CiphertextProbe kUnpackProbes[] = {
    // .text @ 0x14016860D (fb::ExecutionContext)
    {0x14016860DULL, {0x7A, 0x85, 0x4F, 0xA5, 0x82, 0xC9, 0x90, 0xCA, 0xFB, 0x89, 0x2F, 0x46, 0xFA, 0x53, 0xED, 0x64}},
    // .text @ 0x140169F90 (shared virtual no-op stub)
    {0x140169F90ULL, {0x83, 0xE5, 0x51, 0xB7, 0x8A, 0x05, 0xDD, 0xDD, 0x03, 0x0C, 0xF8, 0xE1, 0x76, 0x0B, 0x03, 0xF0}},
    // .text @ 0x14030A0B0 (shared virtual return-false stub)
    {0x14030A0B0ULL, {0xF7, 0x79, 0x1F, 0xAE, 0xC6, 0x17, 0xF7, 0xAA, 0x51, 0xEC, 0x62, 0x34, 0x2F, 0x60, 0x22, 0x04}},
    // typeinfo @ 0x141F717F0 (fb::ClientSettings ClassInfo)
    {0x141F717F0ULL, {0x08, 0x02, 0x44, 0x50, 0x91, 0xEC, 0x5E, 0x72, 0x01, 0x9B, 0xC2, 0xFE, 0x13, 0x4E, 0x77, 0x39}},
    // typeinfo @ 0x141FA9D80 (fb::ClientRaceVehicleComponent ClassInfoData)
    {0x141FA9D80ULL, {0x4C, 0xA2, 0x52, 0x56, 0xDB, 0xF3, 0xDA, 0x06, 0x05, 0x95, 0x4B, 0x50, 0xC2, 0x7A, 0xC8, 0xB0}},
    // fieldinf @ 0x142028000 (start of fieldinf section)
    {0x142028000ULL, {0x13, 0xD8, 0x5E, 0x66, 0xB1, 0x6C, 0xBA, 0x2D, 0x59, 0xED, 0xD1, 0x4F, 0x33, 0xF4, 0x99, 0x2D}},
};

std::atomic<bool> g_unpackConfirmed{false};
std::once_flag g_unpackLogOnce;

bool IsMbiReadable(const MEMORY_BASIC_INFORMATION& mbi) noexcept {
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    if ((mbi.Protect & PAGE_GUARD) != 0) {
        return false;
    }
    const DWORD prot = mbi.Protect & 0xFF;
    return prot == PAGE_READONLY ||
           prot == PAGE_READWRITE ||
           prot == PAGE_WRITECOPY ||
           prot == PAGE_EXECUTE_READ ||
           prot == PAGE_EXECUTE_READWRITE ||
           prot == PAGE_EXECUTE_WRITECOPY;
}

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

void ReadableRangeCache::Build(uintptr_t scanStart, uintptr_t scanEnd) {
    m_ranges.clear();
    if (scanEnd <= scanStart) {
        return;
    }
    m_ranges.reserve(16);

    uintptr_t cur = scanStart;
    while (cur < scanEnd) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        const auto regStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0 || regStart > UINTPTR_MAX - mbi.RegionSize) {
            break;
        }
        const uintptr_t regEnd = regStart + mbi.RegionSize;
        if (regEnd <= cur) {
            break;
        }

        if (IsMbiReadable(mbi)) {
            const uintptr_t clampedStart = std::max(scanStart, regStart);
            const uintptr_t clampedEnd = std::min(scanEnd, regEnd);
            if (clampedEnd > clampedStart) {
                if (!m_ranges.empty() && m_ranges.back().second == clampedStart) {
                    m_ranges.back().second = clampedEnd;
                } else {
                    m_ranges.emplace_back(clampedStart, clampedEnd);
                }
            }
        }
        cur = regEnd;
    }
}

bool ReadableRangeCache::IsReadable(uintptr_t address, size_t size) const noexcept {
    if (address == 0 || size == 0 || address > UINTPTR_MAX - size) {
        return false;
    }
    const uintptr_t end = address + size;
    auto it = std::upper_bound(
        m_ranges.begin(),
        m_ranges.end(),
        address,
        [](uintptr_t val, const std::pair<uintptr_t, uintptr_t>& r) {
            return val < r.first;
        });
    if (it == m_ranges.begin()) {
        return false;
    }
    --it;
    return address >= it->first && end <= it->second;
}

bool IsMemoryReadable(uintptr_t address, size_t size) {
    if (address == 0 || size == 0 || address > UINTPTR_MAX - size) {
        return false;
    }

    uintptr_t cur = address;
    const uintptr_t end = address + size;

    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) {
            return false;
        }
        if (!IsMbiReadable(mbi)) {
            return false;
        }

        const auto regBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize == 0 || regBase > UINTPTR_MAX - mbi.RegionSize) {
            return false;
        }
        const uintptr_t regionEnd = regBase + mbi.RegionSize;
        if (regionEnd <= cur) {
            return false;
        }
        cur = regionEnd;
    }

    return true;
}

std::string WideToUtf8(std::wstring_view wide) noexcept {
    if (wide.empty()) {
        return {};
    }
    try {
        const int wideLen = static_cast<int>(wide.size());
        const int needed = WideCharToMultiByte(
            CP_UTF8, 0, wide.data(), wideLen, nullptr, 0, nullptr, nullptr);
        if (needed <= 0) {
            return {};
        }
        std::string out(static_cast<size_t>(needed), '\0');
        const int written = WideCharToMultiByte(
            CP_UTF8, 0, wide.data(), wideLen, out.data(), needed, nullptr, nullptr);
        if (written <= 0) {
            return {};
        }
        return out;
    } catch (...) {
        return {};
    }
}

namespace {

SRWLOCK g_patchLock = SRWLOCK_INIT;

class ScopedPatchLock {
public:
    ScopedPatchLock() noexcept { AcquireSRWLockExclusive(&g_patchLock); }
    ~ScopedPatchLock() noexcept { ReleaseSRWLockExclusive(&g_patchLock); }
    ScopedPatchLock(const ScopedPatchLock&) = delete;
    ScopedPatchLock& operator=(const ScopedPatchLock&) = delete;
};

} // namespace

bool PatchBytes(uintptr_t address, const void* data, size_t size) {
    if (address == 0 || !data || size == 0) {
        return false;
    }

    ScopedPatchLock lock;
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
        log::Error("Memory: PatchBytesVerified [%s]: memory at 0x%llX is not readable", tag, static_cast<unsigned long long>(address));
        return false;
    }

    const auto* cur = reinterpret_cast<const uint8_t*>(address);
    if (expected && std::memcmp(cur, expected, size) == 0) {
        const bool ok = PatchBytes(address, replacement, size);
        if (ok) {
            log::Debug("Memory: patched [%s] at 0x%llX (%zu bytes)", tag, static_cast<unsigned long long>(address), size);
        }
        return ok;
    }

    if (replacement && std::memcmp(cur, replacement, size) == 0) {
        log::Debug("Memory: PatchBytesVerified [%s] at 0x%llX already applied", tag, static_cast<unsigned long long>(address));
        return true;
    }

    const std::string actualHex = FormatHex(cur, size);
    const std::string expectedHex = expected ? FormatHex(static_cast<const uint8_t*>(expected), size) : "<any>";
    log::Warn(
        "Memory: PatchBytesVerified [%s] mismatch at 0x%llX: expected [%s], found [%s]",
        tag,
        static_cast<unsigned long long>(address),
        expectedHex.c_str(),
        actualHex.c_str());
    return false;
}

bool VerifyBytesEqual(uintptr_t addr, const void* expected, size_t size) noexcept {
    if (!expected || size == 0u || !IsMemoryReadable(addr, size)) {
        return false;
    }
    return std::memcmp(reinterpret_cast<const void*>(addr), expected, size) == 0;
}

bool IsPointerInsideModule(HINSTANCE__* mod, uintptr_t addr) noexcept {
    if (!mod || addr == 0u) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(mod);
    if (!IsMemoryReadable(base, sizeof(IMAGE_DOS_HEADER))) {
        return false;
    }
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
        return false;
    }
    const uintptr_t ntAddr = base + static_cast<uintptr_t>(dos->e_lfanew);
    if (!IsMemoryReadable(ntAddr, sizeof(IMAGE_NT_HEADERS64))) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(ntAddr);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    return IsRangeWithin(addr, 1u, base, base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage));
}

bool PatchVtableSlot(uintptr_t slotAddr, void* newFunc, void** outOrigFunc) {
    if ((slotAddr & 0x7ULL) != 0) {
        log::Error("Memory: PatchVtableSlot: slot 0x%llX is not 8-byte aligned", static_cast<unsigned long long>(slotAddr));
        return false;
    }
    if (!IsMemoryReadable(slotAddr, sizeof(void*))) {
        log::Error("Memory: PatchVtableSlot: slot 0x%llX is not readable", static_cast<unsigned long long>(slotAddr));
        return false;
    }

    ScopedPatchLock lock;
    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(slotAddr), sizeof(void*), PAGE_READWRITE, &oldProtect) &&
        !VirtualProtect(reinterpret_cast<void*>(slotAddr), sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        log::Error(
            "Memory: PatchVtableSlot: VirtualProtect failed at 0x%llX (err=%lu)",
            static_cast<unsigned long long>(slotAddr),
            GetLastError());
        return false;
    }

    void* const prev = InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slotAddr), newFunc);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(slotAddr), sizeof(void*));

    DWORD dummyProtect = 0;
    VirtualProtect(reinterpret_cast<void*>(slotAddr), sizeof(void*), oldProtect, &dummyProtect);

    if (outOrigFunc && *outOrigFunc == nullptr && prev != newFunc) {
        *outOrigFunc = prev;
    }
    return true;
}

bool PatchVtableSlotVerified(
    uintptr_t slotAddr,
    uintptr_t expectedFunc,
    void* newFunc,
    void** outOrigFunc,
    const char* label) {
    const char* tag = label ? label : "unnamed";
    if ((slotAddr & 0x7ULL) != 0) {
        log::Error("Memory: PatchVtableSlotVerified [%s]: slot 0x%llX is not 8-byte aligned", tag, static_cast<unsigned long long>(slotAddr));
        return false;
    }
    if (!IsMemoryReadable(slotAddr, sizeof(void*))) {
        log::Error("Memory: PatchVtableSlotVerified [%s]: slot 0x%llX is not readable", tag, static_cast<unsigned long long>(slotAddr));
        return false;
    }

    ScopedPatchLock lock;
    void* const expectedPtr = reinterpret_cast<void*>(expectedFunc);
    void* const curPtr = *reinterpret_cast<void* const*>(slotAddr);
    if (curPtr == newFunc) {
        log::Debug("Memory: PatchVtableSlotVerified [%s] at 0x%llX already applied", tag, static_cast<unsigned long long>(slotAddr));
        return true;
    }
    if (curPtr != expectedPtr) {
        log::Warn(
            "Memory: PatchVtableSlotVerified [%s] mismatch at 0x%llX: expected 0x%llX, found 0x%llX",
            tag,
            static_cast<unsigned long long>(slotAddr),
            static_cast<unsigned long long>(expectedFunc),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(curPtr)));
        return false;
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(slotAddr), sizeof(void*), PAGE_READWRITE, &oldProtect) &&
        !VirtualProtect(reinterpret_cast<void*>(slotAddr), sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        log::Error(
            "Memory: PatchVtableSlotVerified [%s]: VirtualProtect failed at 0x%llX (err=%lu)",
            tag,
            static_cast<unsigned long long>(slotAddr),
            GetLastError());
        return false;
    }

    void* const prev = InterlockedCompareExchangePointer(
        reinterpret_cast<void* volatile*>(slotAddr),
        newFunc,
        expectedPtr);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(slotAddr), sizeof(void*));

    DWORD dummyProtect = 0;
    VirtualProtect(reinterpret_cast<void*>(slotAddr), sizeof(void*), oldProtect, &dummyProtect);

    if (prev != expectedPtr && prev != newFunc) {
        log::Warn(
            "Memory: PatchVtableSlotVerified [%s] CAS mismatch at 0x%llX: expected 0x%llX, found 0x%llX",
            tag,
            static_cast<unsigned long long>(slotAddr),
            static_cast<unsigned long long>(expectedFunc),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(prev)));
        return false;
    }

    if (outOrigFunc && *outOrigFunc == nullptr && prev != newFunc) {
        *outOrigFunc = prev;
    }
    log::Debug("Memory: patched vtable [%s] at 0x%llX", tag, static_cast<unsigned long long>(slotAddr));
    return true;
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
    if (g_unpackConfirmed.load(std::memory_order_acquire)) {
        return true;
    }

    if (!IsMainExecutableRivalsX64()) {
        return false;
    }

    static constexpr uint8_t kZero16[16] = {};
    for (const CiphertextProbe& probe : kUnpackProbes) {
        if (!IsMemoryReadable(probe.address, sizeof(probe.diskBytes))) {
            return false;
        }
        const auto* live = reinterpret_cast<const uint8_t*>(probe.address);
        if (std::memcmp(live, probe.diskBytes, sizeof(probe.diskBytes)) == 0 ||
            std::memcmp(live, kZero16, sizeof(kZero16)) == 0) {
            return false;
        }
    }

    g_unpackConfirmed.store(true, std::memory_order_release);
    std::call_once(g_unpackLogOnce, []() {
        const std::string execHex = FormatHex(reinterpret_cast<const uint8_t*>(0x14016860DULL), 8);
        const std::string stubHex = FormatHex(reinterpret_cast<const uint8_t*>(0x140169F90ULL), 8);
        log::Info(
            "Detected unpacked NFS14.exe (.text/typeinfo/fieldinf): [0x14016860D]=[%s] [0x140169F90]=[%s]",
            execHex.c_str(),
            stubHex.c_str());
    });
    return true;
}

} // namespace ru::mem
