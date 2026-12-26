// SPDX-License-Identifier: MIT
#pragma once

#include "core/Memory.h"

#include <excpt.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ru::seh {

// Validates that an address lies in canonical Win64 user-mode virtual address space
// (above the 64 KiB null guard page and below the kernel boundary).
constexpr bool IsPlausibleUserPtr(uintptr_t addr) noexcept {
    return addr >= 0x10000ULL && addr <= 0x00007FFFFFFEFFFFULL;
}

constexpr bool IsPlausibleAlignedPtr(uintptr_t addr, size_t alignment) noexcept {
    return IsPlausibleUserPtr(addr) && (alignment <= 1u || (addr & (alignment - 1u)) == 0u);
}

// Per-site atomic SEH fault record (trivially destructible; safe in static/global storage).
struct FaultSite {
    const char*           name = nullptr;
    std::atomic<uint32_t> count{0};
    std::atomic<uint32_t> lastCode{0};
    std::atomic<bool>     registered{false};
    std::atomic<bool>     loggedOnce{false};
};

// Lock-free, zero-allocation SEH filter helper. Increments site.count, stores exceptionCode,
// registers site on first hit, and returns EXCEPTION_EXECUTE_HANDLER (1).
int RecordFaultFilter(FaultSite& site, unsigned long exceptionCode) noexcept;

// Logs a warning at most once for `site` if at least one fault occurred.
// Safe to call from normal threads outside module locks (not from HangDebugger or audio DSP threads).
void ReportFaultOnce(FaultSite& site) noexcept;

// Emits a summary warning line at shutdown for every FaultSite that recorded >= 1 fault.
void DumpFaultSummary() noexcept;

// Zero-syscall, SEH-guarded scalar & string readers (trivially destructible locals only).
bool SafeReadPtr(uintptr_t addr, uintptr_t& out) noexcept;
bool SafeReadU8(uintptr_t addr, uint8_t& out) noexcept;
bool SafeReadU16(uintptr_t addr, uint16_t& out) noexcept;
bool SafeReadI32(uintptr_t addr, int32_t& out) noexcept;
bool SafeReadU32(uintptr_t addr, uint32_t& out) noexcept;
bool SafeReadU64(uintptr_t addr, uint64_t& out) noexcept;
bool SafeReadF32(uintptr_t addr, float& out) noexcept;
bool SafeReadCStr(uintptr_t ptrAddr, const char*& outStr, size_t maxLen = 256u) noexcept;
bool SafeWriteU8(uintptr_t addr, uint8_t val) noexcept;

// SEH-guarded scalar write for writable runtime objects ONLY (no VirtualProtect fallback).
// Returns false on access violation so a bad pointer never corrupts read-only data or code.
template <typename T>
bool WriteFieldSafeNoProtect(uintptr_t fieldAddr, const T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "WriteFieldSafeNoProtect requires trivially copyable types");
    if (!IsPlausibleUserPtr(fieldAddr) || fieldAddr > (0x00007FFFFFFEFFFFULL - sizeof(T))) {
        return false;
    }
    __try {
        *reinterpret_cast<T*>(fieldAddr) = value;
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return false;
    }
}

// SEH-guarded scalar write for EBX / blueprint asset patching, with VirtualProtect fallback
// when an asset partition page is read-only. Do NOT use on runtime heap/stack objects.
template <typename T>
void WriteFieldSafe(uintptr_t fieldAddr, const T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>, "WriteFieldSafe requires trivially copyable types");
    constexpr unsigned long kExceptionAccessViolation = 0xC0000005UL;
    if (!IsPlausibleUserPtr(fieldAddr) || fieldAddr > (0x00007FFFFFFEFFFFULL - sizeof(T))) {
        return;
    }
    bool wroteDirect = false;
    unsigned long exCode = 0;
    __try {
        *reinterpret_cast<T*>(fieldAddr) = value;
        wroteDirect = true;
    } __except ((exCode = GetExceptionCode()), 1 /* EXCEPTION_EXECUTE_HANDLER */) {
        wroteDirect = false;
    }
    if (!wroteDirect && exCode == kExceptionAccessViolation) {
        (void)ru::mem::PatchBytes(fieldAddr, &value, sizeof(T));
    }
}

} // namespace ru::seh
