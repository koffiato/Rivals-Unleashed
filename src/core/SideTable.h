// SPDX-License-Identifier: MIT
#pragma once

#include <windows.h>

#include <cstddef>
#include <memory>
#include <unordered_map>

namespace ru {

// Thread-safe per-instance side-table backed by SRWLOCK and heap-allocated Value nodes.
// Storing std::unique_ptr<Value> guarantees that returned Value& / Value* references remain
// valid across concurrent insertions and hash bucket rehashes, and moving erased nodes out
// before releasing the lock prevents any re-entrant destructor deadlock.
template <typename Key, typename Value>
class SideTable {
public:
    SideTable() = default;
    SideTable(const SideTable&) = delete;
    SideTable& operator=(const SideTable&) = delete;

    Value& GetOrCreate(const Key* key) {
        AcquireSRWLockShared(&m_lock);
        auto it = m_map.find(key);
        if (it != m_map.end()) {
            Value* ptr = it->second.get();
            ReleaseSRWLockShared(&m_lock);
            return *ptr;
        }
        ReleaseSRWLockShared(&m_lock);

        AcquireSRWLockExclusive(&m_lock);
        auto& slot = m_map[key];
        if (!slot) {
            slot = std::make_unique<Value>();
        }
        Value* ptr = slot.get();
        ReleaseSRWLockExclusive(&m_lock);
        return *ptr;
    }

    Value* Find(const Key* key) {
        AcquireSRWLockShared(&m_lock);
        auto it = m_map.find(key);
        Value* ptr = (it != m_map.end()) ? it->second.get() : nullptr;
        ReleaseSRWLockShared(&m_lock);
        return ptr;
    }

    const Value* Find(const Key* key) const {
        AcquireSRWLockShared(&m_lock);
        auto it = m_map.find(key);
        const Value* ptr = (it != m_map.end()) ? it->second.get() : nullptr;
        ReleaseSRWLockShared(&m_lock);
        return ptr;
    }

    bool Erase(const Key* key) {
        std::unique_ptr<Value> removed;
        AcquireSRWLockExclusive(&m_lock);
        auto it = m_map.find(key);
        if (it != m_map.end()) {
            removed = std::move(it->second);
            m_map.erase(it);
        }
        ReleaseSRWLockExclusive(&m_lock);
        return removed != nullptr;
    }

    void Clear() {
        std::unordered_map<const Key*, std::unique_ptr<Value>> oldMap;
        AcquireSRWLockExclusive(&m_lock);
        oldMap.swap(m_map);
        ReleaseSRWLockExclusive(&m_lock);
    }

    size_t Size() const {
        AcquireSRWLockShared(&m_lock);
        const size_t n = m_map.size();
        ReleaseSRWLockShared(&m_lock);
        return n;
    }

private:
    mutable SRWLOCK m_lock = SRWLOCK_INIT;
    std::unordered_map<const Key*, std::unique_ptr<Value>> m_map;
};

} // namespace ru
