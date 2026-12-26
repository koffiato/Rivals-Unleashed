// SPDX-License-Identifier: MIT
#include "core/SehMemory.h"

#include "core/Logger.h"

#include <windows.h>

#include <algorithm>

namespace ru::seh {
namespace {

constexpr size_t kMaxFaultSites = 256u;
std::atomic<FaultSite*> g_faultSites[kMaxFaultSites]{};
std::atomic<size_t>     g_faultSiteCount{0};

void RegisterFaultSite(FaultSite* site) noexcept {
    if (site == nullptr) {
        return;
    }
    bool expected = false;
    if (!site->registered.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;
    }
    const size_t idx = g_faultSiteCount.fetch_add(1u, std::memory_order_acq_rel);
    if (idx < kMaxFaultSites) {
        g_faultSites[idx].store(site, std::memory_order_release);
    }
}

} // namespace

int RecordFaultFilter(FaultSite& site, unsigned long exceptionCode) noexcept {
    const uint32_t prev = site.count.fetch_add(1u, std::memory_order_acq_rel);
    site.lastCode.store(static_cast<uint32_t>(exceptionCode), std::memory_order_release);
    if (prev == 0u) {
        RegisterFaultSite(&site);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void ReportFaultOnce(FaultSite& site) noexcept {
    const uint32_t count = site.count.load(std::memory_order_acquire);
    if (count == 0u) {
        return;
    }
    if (!site.loggedOnce.exchange(true, std::memory_order_acq_rel)) {
        ru::log::Warn(
            "SEH fault recorded at '%s' (code=0x%08X, count=%u).",
            site.name ? site.name : "<unnamed>",
            site.lastCode.load(std::memory_order_acquire),
            count);
    }
}

void DumpFaultSummary() noexcept {
    const size_t total = (std::min)(g_faultSiteCount.load(std::memory_order_acquire), kMaxFaultSites);
    for (size_t i = 0; i < total; ++i) {
        FaultSite* site = g_faultSites[i].load(std::memory_order_acquire);
        if (site == nullptr) {
            continue;
        }
        const uint32_t count = site->count.load(std::memory_order_acquire);
        if (count > 0u) {
            ru::log::Warn(
                "SEH summary [%s]: count=%u, lastCode=0x%08X.",
                site->name ? site->name : "<unnamed>",
                count,
                site->lastCode.load(std::memory_order_acquire));
        }
    }
}

bool SafeReadPtr(uintptr_t addr, uintptr_t& out) noexcept {
    if (!IsPlausibleAlignedPtr(addr, sizeof(uintptr_t))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU8(uintptr_t addr, uint8_t& out) noexcept {
    if (!IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint8_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU16(uintptr_t addr, uint16_t& out) noexcept {
    if (!IsPlausibleUserPtr(addr) || addr > (0x00007FFFFFFEFFFFULL - sizeof(uint16_t))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint16_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadI32(uintptr_t addr, int32_t& out) noexcept {
    if (!IsPlausibleAlignedPtr(addr, sizeof(int32_t))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const int32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU32(uintptr_t addr, uint32_t& out) noexcept {
    if (!IsPlausibleAlignedPtr(addr, sizeof(uint32_t))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadU64(uintptr_t addr, uint64_t& out) noexcept {
    uintptr_t val = 0;
    if (!SafeReadPtr(addr, val)) {
        return false;
    }
    out = static_cast<uint64_t>(val);
    return true;
}

bool SafeReadF32(uintptr_t addr, float& out) noexcept {
    if (!IsPlausibleAlignedPtr(addr, sizeof(float))) {
        return false;
    }
    __try {
        out = *reinterpret_cast<const float*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeReadCStr(uintptr_t ptrAddr, const char*& outStr, size_t maxLen) noexcept {
    outStr = nullptr;
    uintptr_t strPtr = 0;
    if (!SafeReadPtr(ptrAddr, strPtr) || !IsPlausibleUserPtr(strPtr)) {
        return false;
    }
    __try {
        const char* p = reinterpret_cast<const char*>(strPtr);
        for (size_t i = 0; i < maxLen; ++i) {
            if (p[i] == '\0') {
                outStr = p;
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWriteU8(uintptr_t addr, uint8_t val) noexcept {
    if (!IsPlausibleUserPtr(addr)) {
        return false;
    }
    __try {
        *reinterpret_cast<uint8_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace ru::seh
