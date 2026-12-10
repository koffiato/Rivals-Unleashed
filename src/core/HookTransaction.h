// SPDX-License-Identifier: MIT
#pragma once

#include "core/NoDestruct.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ru::hooks {

// Verifies RtlLookupFunctionEntry(.pdata) bounds for `fnStart`.
// When `exactEnd` is false, checks actualEnd >= expectedEnd; when true, checks actualEnd == expectedEnd.
bool VerifyFunctionPdata(
    uintptr_t fnStart,
    uintptr_t expectedEnd,
    const char* label,
    bool exactEnd = false) noexcept;

// Verifies RtlLookupFunctionEntry(.pdata) bounds for the function containing `siteAddr`.
bool VerifyFunctionPdataContaining(
    uintptr_t siteAddr,
    uintptr_t expectedBegin,
    uintptr_t expectedEnd,
    const char* label,
    bool exactEnd = true) noexcept;

// Verifies `len` readable bytes at `addr` match `expected`.
bool VerifyPrologueBytes(
    uintptr_t addr,
    const uint8_t* expected,
    size_t len,
    const char* label) noexcept;

// Verifies both .pdata bounds and unpacked prologue bytes before hooking.
bool VerifyFunctionPdataAndPrologue(
    uintptr_t fnStart,
    uintptr_t expectedEnd,
    const uint8_t* expectedPrologue,
    size_t prologueLen,
    const char* label,
    bool exactEnd = false) noexcept;

// Stack-only RAII active-call counter guard paired with DrainActiveCalls().
template <typename CounterT>
class ScopedActiveCall {
public:
    explicit ScopedActiveCall(std::atomic<CounterT>& counter) noexcept : m_counter(counter) {
        m_counter.fetch_add(static_cast<CounterT>(1), std::memory_order_acq_rel);
    }
    ~ScopedActiveCall() noexcept {
        m_counter.fetch_sub(static_cast<CounterT>(1), std::memory_order_acq_rel);
    }
    ScopedActiveCall(const ScopedActiveCall&) = delete;
    ScopedActiveCall& operator=(const ScopedActiveCall&) = delete;

private:
    std::atomic<CounterT>& m_counter;
};

// Spins in 1 ms sleeps until `counter == 0` or `maxWaitMs` expires. Returns true if drained to zero.
bool DrainActiveCalls(std::atomic<uint32_t>& counter, int maxWaitMs = 200) noexcept;
bool DrainActiveCalls(std::atomic<int>& counter, int maxWaitMs = 200) noexcept;

// Stack-only RAII transaction for atomic multi-site hook/vtable/byte-patch installation.
// Rolls back all applied mutations in reverse order if Commit() is not called before destruction.
class HookTransaction {
public:
    static constexpr size_t kMaxEntries = 32u;

    HookTransaction() noexcept = default;
    ~HookTransaction() noexcept {
        if (!m_committed) {
            Rollback();
        }
    }

    HookTransaction(const HookTransaction&) = delete;
    HookTransaction& operator=(const HookTransaction&) = delete;

    // Optional active-call counter drained on Rollback() after resetting SafetyHooks.
    void SetDrainCounter(std::atomic<uint32_t>* counter, int maxWaitMs = 200) noexcept;
    void SetDrainCounter(std::atomic<int>* counter, int maxWaitMs = 200) noexcept;

    bool AddInline(
        ru::NoDestruct<SafetyHookInline>& slot,
        uintptr_t target,
        void* detour,
        const char* label) noexcept;

    bool AddInlineVerified(
        ru::NoDestruct<SafetyHookInline>& slot,
        uintptr_t target,
        uintptr_t expectedEnd,
        const uint8_t* prologue,
        size_t prologueLen,
        void* detour,
        const char* label,
        bool exactEnd = false) noexcept;

    bool AddMid(
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t target,
        safetyhook::MidHookFn detour,
        const char* label) noexcept;

    bool AddMidVerified(
        ru::NoDestruct<SafetyHookMid>& slot,
        uintptr_t target,
        const uint8_t* expectedBytes,
        size_t expectedLen,
        safetyhook::MidHookFn detour,
        const char* label) noexcept;

    bool AddVtablePatch(
        uintptr_t slotAddr,
        void* newFunc,
        void** outOrig,
        const char* label) noexcept;

    bool AddBytePatchVerified(
        uintptr_t addr,
        const void* expected,
        const void* replacement,
        size_t size,
        const char* label) noexcept;

    void Commit() noexcept { m_committed = true; }
    void Rollback() noexcept;

    size_t AppliedCount() const noexcept { return m_count; }

private:
    enum class Kind : uint8_t {
        Inline = 0,
        Mid    = 1,
        Vtable = 2,
        Bytes  = 3,
    };

    struct Entry {
        Kind      kind = Kind::Inline;
        void*     slotPtr = nullptr;
        uintptr_t target = 0;
        void*     origPtr = nullptr;
        uint8_t   origBytes[32]{};
        size_t    byteLen = 0;
        bool      revertOnRollback = true;
    };

    Entry                  m_entries[kMaxEntries]{};
    size_t                 m_count = 0;
    bool                   m_committed = false;
    std::atomic<uint32_t>* m_drainU32 = nullptr;
    std::atomic<int>*      m_drainI32 = nullptr;
    int                    m_drainMs = 200;
};

} // namespace ru::hooks
