// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <unordered_map>

namespace ru {

// Thread-safe per-instance side-table backed by SRWLOCK and heap-allocated Value nodes.
// Storing std::shared_ptr<Value> keeps erased nodes alive for active shared callers and guarantees
// that elements remain valid across concurrent insertions and hash bucket rehashes.
// Moving erased nodes out before releasing the lock prevents any re-entrant destructor deadlock.
template <typename Key, typename Value>
class SideTable {
public:
    SideTable() = default;
    SideTable(const SideTable&) = delete;
    SideTable& operator=(const SideTable&) = delete;

    std::shared_ptr<Value> GetOrCreateShared(const Key* key) {
        if (m_size.load(std::memory_order_acquire) != 0u) {
            SrwSharedGuard guard(m_lock);
            auto it = m_map.find(key);
            if (it != m_map.end() && it->second) {
                return it->second;
            }
        }

        SrwExclusiveGuard guard(m_lock);
        auto& slot = m_map[key];
        if (!slot) {
            slot = std::make_shared<Value>();
        }
        m_size.store(m_map.size(), std::memory_order_release);
        return slot;
    }

    std::shared_ptr<Value> FindShared(const Key* key) {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return {};
        }
        SrwSharedGuard guard(m_lock);
        auto it = m_map.find(key);
        return (it != m_map.end()) ? it->second : std::shared_ptr<Value>{};
    }

    std::shared_ptr<const Value> FindShared(const Key* key) const {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return {};
        }
        SrwSharedGuard guard(m_lock);
        auto it = m_map.find(key);
        return (it != m_map.end()) ? it->second : std::shared_ptr<const Value>{};
    }

    template <typename Fn>
    bool WithFound(const Key* key, Fn&& fn) {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        SrwExclusiveGuard guard(m_lock);
        auto it = m_map.find(key);
        if (it == m_map.end() || !it->second) {
            return false;
        }
        fn(*it->second);
        return true;
    }

    template <typename Fn>
    bool WithFoundConst(const Key* key, Fn&& fn) const {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        SrwSharedGuard guard(m_lock);
        auto it = m_map.find(key);
        if (it == m_map.end() || !it->second) {
            return false;
        }
        fn(static_cast<const Value&>(*it->second));
        return true;
    }

    template <typename Fn>
    bool WithFoundMut(const Key* key, Fn&& fn) {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        SrwExclusiveGuard guard(m_lock);
        auto it = m_map.find(key);
        if (it == m_map.end() || !it->second) {
            return false;
        }
        fn(*it->second);
        return true;
    }

    template <typename Fn>
    void WithOrCreateMut(const Key* key, Fn&& fn) {
        SrwExclusiveGuard guard(m_lock);
        auto& slot = m_map[key];
        if (!slot) {
            slot = std::make_shared<Value>();
        }
        m_size.store(m_map.size(), std::memory_order_release);
        fn(*slot);
    }

    bool Erase(const Key* key) {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return false;
        }
        std::shared_ptr<Value> removed;
        {
            SrwExclusiveGuard guard(m_lock);
            auto it = m_map.find(key);
            if (it != m_map.end()) {
                removed = std::move(it->second);
                m_map.erase(it);
                m_size.store(m_map.size(), std::memory_order_release);
            }
        }
        return removed != nullptr;
    }

    void Clear() {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return;
        }
        std::unordered_map<const Key*, std::shared_ptr<Value>> oldMap;
        {
            SrwExclusiveGuard guard(m_lock);
            oldMap.swap(m_map);
            m_size.store(0u, std::memory_order_release);
        }
    }

    template <typename Fn>
    void ForEachConst(Fn&& fn) const {
        if (m_size.load(std::memory_order_acquire) == 0u) {
            return;
        }
        SrwSharedGuard guard(m_lock);
        for (const auto& kv : m_map) {
            if (kv.second) {
                fn(kv.first, static_cast<const Value&>(*kv.second));
            }
        }
    }

    size_t Size() const noexcept {
        return m_size.load(std::memory_order_acquire);
    }

private:
    struct SrwSharedGuard {
        SRWLOCK& lock;
        explicit SrwSharedGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockShared(&lock); }
        ~SrwSharedGuard() noexcept { ReleaseSRWLockShared(&lock); }
        SrwSharedGuard(const SrwSharedGuard&) = delete;
        SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
    };

    struct SrwExclusiveGuard {
        SRWLOCK& lock;
        explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(l) { AcquireSRWLockExclusive(&lock); }
        ~SrwExclusiveGuard() noexcept { ReleaseSRWLockExclusive(&lock); }
        SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
        SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
    };

    mutable SRWLOCK m_lock = SRWLOCK_INIT;
    std::atomic<size_t> m_size{0u};
    std::unordered_map<const Key*, std::shared_ptr<Value>> m_map;
};

} // namespace ru
