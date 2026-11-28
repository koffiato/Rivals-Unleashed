// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace ru::mem {

// Allocates a RWX page within +/- 2 GB of targetAddr so 32-bit relative branches can reach it.
void* AllocatePageNearAddress(void* targetAddr);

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
    union {
        FuncPtr m;
        void* p;
    } u{f};
    return u.p;
}

// Atomically patches an 8-byte vtable or IAT slot and optionally records the previous pointer.
bool PatchVtableSlot(uintptr_t slotAddr, void* newFunc, void** outOrigFunc = nullptr);

// Checks whether a virtual memory range is committed and readable.
bool IsMemoryReadable(uintptr_t address, size_t size);

// Checks whether the host process main module is NFS14.exe v1.4.0.0 x64 (base 0x140000000, timestamp 0x52F0EC6F).
bool IsMainExecutableRivalsX64();

// Checks whether Core/Activation64.dll has finished decrypting NFS14.exe's .text section in memory.
bool IsExecutableUnpacked();

} // namespace ru::mem
