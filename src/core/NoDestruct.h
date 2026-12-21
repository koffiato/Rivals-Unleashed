// SPDX-License-Identifier: MIT
#pragma once

#include <new>
#include <type_traits>
#include <utility>

namespace ru {

// Placement-constructed storage wrapper whose destructor is a trivial no-op.
// Intended for file-scope hook objects (e.g. SafetyHookInline / SafetyHookMid)
// so that CRT atexit / DLL_PROCESS_DETACH never tears down active detours
// while other threads may still be executing through them, and without
// incurring thread-safe local static initialization (_Init_thread / .tls$).
template <typename T>
class NoDestruct {
public:
    NoDestruct() {
        ::new (static_cast<void*>(m_storage)) T();
    }

    template <typename Arg, typename... Args>
        requires(!std::is_same_v<std::remove_cvref_t<Arg>, NoDestruct> &&
                 std::is_constructible_v<T, Arg, Args...>)
    explicit NoDestruct(Arg&& arg, Args&&... args) {
        ::new (static_cast<void*>(m_storage)) T(std::forward<Arg>(arg), std::forward<Args>(args)...);
    }

    ~NoDestruct() = default;

    NoDestruct(const NoDestruct&) = delete;
    NoDestruct& operator=(const NoDestruct&) = delete;

    NoDestruct& operator=(T&& value) {
        *get() = std::move(value);
        return *this;
    }

    T* get() noexcept {
        return std::launder(reinterpret_cast<T*>(m_storage));
    }

    const T* get() const noexcept {
        return std::launder(reinterpret_cast<const T*>(m_storage));
    }

    T& operator*() noexcept {
        return *get();
    }

    const T& operator*() const noexcept {
        return *get();
    }

    T* operator->() noexcept {
        return get();
    }

    const T* operator->() const noexcept {
        return get();
    }

    explicit operator bool() const noexcept {
        return static_cast<bool>(*get());
    }

private:
    alignas(T) unsigned char m_storage[sizeof(T)];
};

} // namespace ru
