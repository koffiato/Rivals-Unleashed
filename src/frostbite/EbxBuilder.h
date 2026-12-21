// SPDX-License-Identifier: MIT
#pragma once

#include "core/SehMemory.h"
#include "frostbite/Types.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ru::frostbite {

// Shared Frostbite UI DataContainer vtables (NFS14.exe v1.4.0.0 x64).
constexpr uintptr_t kVtableUIWidgetBlueprint       = 0x1414AB278ULL;
constexpr uintptr_t kVtableWidgetRefEntityData     = 0x1414AB7D8ULL;
constexpr uintptr_t kVtableRaceUIFillEntityData    = 0x1415C4A18ULL;
constexpr uintptr_t kVtableRaceUITextFieldData     = 0x1415C4FF8ULL;

struct DynamicLink {
    fb::s32 id;
};
static_assert(sizeof(DynamicLink) == 0x04);

struct EventSpec {
    fb::s32 id;
};
static_assert(sizeof(EventSpec) == 0x04);

struct EventConnection {
    fb::DataContainer* source;
    fb::DataContainer* target;
    EventSpec sourceEvent;
    EventSpec targetEvent;
    uint32_t targetType;
};
static_assert(sizeof(EventConnection) == 0x20);

// Frostbite 32-bit string hash (DJB2-XOR: h = 5381; h = h * 33 ^ byte).
constexpr uint32_t HashString32(const char* s) noexcept {
    uint32_t h = 5381U;
    if (!s) {
        return h;
    }
    while (*s != '\0') {
        h = ((h * 33U) ^ static_cast<unsigned char>(*s)) & 0xFFFFFFFFU;
        ++s;
    }
    return h;
}

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept;
bool ContainsIgnoreCase(const char* haystack, const char* needle) noexcept;

void* AllocPermanentAligned(size_t size, size_t alignment = 16) noexcept;
void PinDataContainerRefCount(void* obj) noexcept;
const char* GetEmptyFbCString() noexcept;
void* CloneDataContainer(const void* src, size_t byteSize) noexcept;
void* GetEmptyFbArray() noexcept;

// Allocates a Frostbite array with a 16-byte prefix so m_firstElement is 16-byte aligned
// and [-1] stores the element count. Returns GetEmptyFbArray() for count == 0 and nullptr on error.
template <typename T>
T* AllocFbArray(const T* items, size_t count) noexcept {
    if (count == 0) {
        return static_cast<T*>(GetEmptyFbArray());
    }
    if (items == nullptr || count > (SIZE_MAX - 16u) / sizeof(T)) {
        return nullptr;
    }
    const size_t totalBytes = 16u + count * sizeof(T);
    auto* raw = static_cast<uint8_t*>(AllocPermanentAligned(totalBytes, 16));
    if (!raw) {
        return nullptr;
    }
    auto* firstElem = reinterpret_cast<T*>(raw + 16);
    reinterpret_cast<int32_t*>(firstElem)[-1] = static_cast<int32_t>(count);
    std::memcpy(firstElem, items, count * sizeof(T));
    return firstElem;
}

template <typename T>
size_t ReadFbArraySpan(uintptr_t arrayFieldAddr, const T*& outPtr) noexcept {
    outPtr = nullptr;
    uintptr_t dataAddr = 0;
    if (!ru::seh::SafeReadPtr(arrayFieldAddr, dataAddr) || !ru::seh::IsPlausibleUserPtr(dataAddr)) {
        return 0;
    }
    int32_t count = 0;
    if (!ru::seh::SafeReadI32(dataAddr - sizeof(int32_t), count) || count <= 0 || count > 8192) {
        return 0;
    }
    outPtr = reinterpret_cast<const T*>(dataAddr);
    return static_cast<size_t>(count);
}

} // namespace ru::frostbite
