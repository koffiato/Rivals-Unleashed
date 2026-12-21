// SPDX-License-Identifier: MIT
#include "frostbite/EbxBuilder.h"

#include "core/SehMemory.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace ru::frostbite {

bool MatchSuffixIgnoreCase(const char* str, const char* suffix) noexcept {
    if (!str || !suffix) {
        return false;
    }
    const size_t sLen = std::strlen(str);
    const size_t xLen = std::strlen(suffix);
    if (sLen < xLen) {
        return false;
    }
    const char* tail = str + (sLen - xLen);
    for (size_t i = 0; i < xLen; ++i) {
        unsigned char a = static_cast<unsigned char>(tail[i]);
        unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (a >= 'A' && a <= 'Z') {
            a = static_cast<unsigned char>(a - 'A' + 'a');
        }
        if (b >= 'A' && b <= 'Z') {
            b = static_cast<unsigned char>(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}

bool ContainsIgnoreCase(const char* haystack, const char* needle) noexcept {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    const size_t hLen = std::strlen(haystack);
    const size_t nLen = std::strlen(needle);
    if (hLen < nLen) {
        return false;
    }
    for (size_t i = 0; i + nLen <= hLen; ++i) {
        bool match = true;
        for (size_t j = 0; j < nLen; ++j) {
            unsigned char a = static_cast<unsigned char>(haystack[i + j]);
            unsigned char b = static_cast<unsigned char>(needle[j]);
            if (a >= 'A' && a <= 'Z') {
                a = static_cast<unsigned char>(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = static_cast<unsigned char>(b - 'A' + 'a');
            }
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

void* AllocPermanentAligned(size_t size, size_t alignment) noexcept {
    const size_t safeSize = std::max<size_t>(size, 16);
    void* mem = _aligned_malloc(safeSize, alignment);
    if (mem) {
        std::memset(mem, 0, safeSize);
    }
    return mem;
}

void PinDataContainerRefCount(void* obj) noexcept {
    if (!obj) {
        return;
    }
    // DataContainer layout:
    //   +0x08 (uint16_t): m_refCnt (pinned to 0x7FFF so 32-bit xadd never reaches 0 or carries).
    //   +0x0A (uint16_t): m_flags (clear 0x0100 GUID-prefix & 0x0800 destroyed, set 0x2000 in-place).
    const auto base = reinterpret_cast<uintptr_t>(obj);
    *reinterpret_cast<uint16_t*>(base + 0x08) = 0x7FFFU;
    uint16_t& flags = *reinterpret_cast<uint16_t*>(base + 0x0A);
    flags = static_cast<uint16_t>((flags & ~0x0900U) | 0x2000U);
}

// fb::CString::~CString (0x14011D710) skips freeing only when pointing to 0x141A720A0.
const char* GetEmptyFbCString() noexcept {
    constexpr uintptr_t kEngineEmptyCStringAddr = 0x141A720A0ULL;
    uint8_t firstByte = 0xFF;
    if (ru::seh::SafeReadU8(kEngineEmptyCStringAddr, firstByte) && firstByte == 0) {
        return reinterpret_cast<const char*>(kEngineEmptyCStringAddr);
    }
    return "";
}

void* CloneDataContainer(const void* src, size_t byteSize) noexcept {
    if (!src || byteSize < 0x10) {
        return nullptr;
    }
    void* dst = AllocPermanentAligned(byteSize, 16);
    if (!dst) {
        return nullptr;
    }
    std::memcpy(dst, src, byteSize);
    PinDataContainerRefCount(dst);
    return dst;
}

// fb::Array<T> / fb::RefArray<T> must point to a 16-byte aligned buffer with count == 0 at [-1].
void* GetEmptyFbArray() noexcept {
    alignas(16) static uint8_t s_emptyArrayBuf[32]{};
    return s_emptyArrayBuf + 16;
}

} // namespace ru::frostbite
