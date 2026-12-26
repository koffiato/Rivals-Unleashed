// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct HINSTANCE__;

namespace ru::mem {

template <typename T>
inline void SafeRelease(T*& ptr) noexcept {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

// Overflow-safe check that [address, address + size) lies completely within [regionStart, regionEnd).
// Prevents 64-bit wraparound crashes (e.g. when address == 0xFFFFFFFFFFFFFFFFULL).
constexpr bool IsRangeWithin(
    uintptr_t address,
    size_t size,
    uintptr_t regionStart,
    uintptr_t regionEnd) noexcept {
    return regionEnd >= regionStart &&
           address >= regionStart &&
           address <= regionEnd &&
           size <= (regionEnd - address);
}

// Fast snapshot of committed, non-guarded readable virtual memory intervals within [scanStart, scanEnd)
// so large reflection/vtable scans never trigger PAGE_NOACCESS / PAGE_GUARD / execute-only faults.
class ReadableRangeCache {
public:
    void Build(uintptr_t scanStart, uintptr_t scanEnd);
    bool IsReadable(uintptr_t address, size_t size) const noexcept;

private:
    std::vector<std::pair<uintptr_t, uintptr_t>> m_ranges;
};

// Converts a UTF-16 string to UTF-8 (returns empty string on empty input or error).
std::string WideToUtf8(std::wstring_view wide) noexcept;

// Safely patches memory, restoring original VirtualProtect permissions and flushing icache.
bool PatchBytes(uintptr_t address, const void* data, size_t size);

// Checks that [addr, addr + size) is readable and matches expected bytes exactly.
bool VerifyBytesEqual(uintptr_t addr, const void* expected, size_t size) noexcept;

// Checks whether addr lies inside a loaded PE module's mapped image bounds.
bool IsPointerInsideModule(HINSTANCE__* mod, uintptr_t addr) noexcept;
inline bool IsPointerInsideModule(HINSTANCE__* mod, const void* ptr) noexcept {
    return IsPointerInsideModule(mod, reinterpret_cast<uintptr_t>(ptr));
}

// Pure-ASCII case folding, bounded comparison, and printable-name sanitization helpers.
constexpr char AsciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

inline bool AsciiEqualsIgnoreCase(const char* a, const char* b, size_t maxLen = 128u) noexcept {
    if (!a || !b) {
        return false;
    }
    for (size_t i = 0; i < maxLen; ++i) {
        const char ca = AsciiLower(a[i]);
        const char cb = AsciiLower(b[i]);
        if (ca != cb) {
            return false;
        }
        if (ca == '\0') {
            return true;
        }
    }
    return false;
}

inline bool AsciiEqualsIgnoreCase(const char* a, size_t aLen, const char* b) noexcept {
    if (!a || !b) {
        return false;
    }
    for (size_t i = 0; i < aLen; ++i) {
        const char bc = b[i];
        if (bc == '\0') {
            return false;
        }
        if (AsciiLower(a[i]) != AsciiLower(bc)) {
            return false;
        }
    }
    return b[aLen] == '\0';
}

inline void CopySafeAsciiName(const char* src, char* dst, size_t dstSize) noexcept {
    if (!dst || dstSize == 0u) {
        return;
    }
    dst[0] = '\0';
    const uintptr_t srcAddr = reinterpret_cast<uintptr_t>(src);
    if (srcAddr < 0x10000ULL || srcAddr > 0x00007FFFFFFEFFFFULL) {
        return;
    }
    size_t i = 0;
    for (; i + 1u < dstSize; ++i) {
        const char c = src[i];
        if (c == '\0') {
            break;
        }
        dst[i] = (c >= 0x20 && c <= 0x7E) ? c : '?';
    }
    dst[i] = '\0';
}

template <size_t N>
inline void CopySafeAsciiName(const char* src, char (&dst)[N]) noexcept {
    CopySafeAsciiName(src, dst, N);
}

// Verifies current bytes match expected (or already match replacement) before patching.
bool PatchBytesVerified(
    uintptr_t address,
    const void* expected,
    const void* replacement,
    size_t size,
    const char* label);

// Converts a C++ member function pointer to a raw code pointer for vtable/detour installation.
template <typename FuncPtr>
inline void* MemberFuncToPtr(FuncPtr f) {
    static_assert(sizeof(FuncPtr) == sizeof(void*), "MemberFuncToPtr only supports single-inheritance member pointers");
    union {
        FuncPtr m;
        void* p;
    } u{f};
    return u.p;
}

// Atomically patches an 8-byte vtable or IAT slot and optionally records the previous pointer.
bool PatchVtableSlot(uintptr_t slotAddr, void* newFunc, void** outOrigFunc = nullptr);

// Verifies an 8-byte vtable slot matches expectedFunc (or newFunc) and atomically swaps it.
bool PatchVtableSlotVerified(
    uintptr_t slotAddr,
    uintptr_t expectedFunc,
    void* newFunc,
    void** outOrigFunc,
    const char* label);

// Checks whether a virtual memory range is committed and readable.
bool IsMemoryReadable(uintptr_t address, size_t size);

// Checks whether the host process main module is NFS14.exe v1.4.0.0 x64 (base 0x140000000, timestamp 0x52F0EC6F).
bool IsMainExecutableRivalsX64();

// Checks whether Core/Activation64.dll has finished decrypting NFS14.exe's .text/typeinfo/fieldinf sections.
bool IsExecutableUnpacked();

} // namespace ru::mem
