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
