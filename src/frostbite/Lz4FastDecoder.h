// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

extern "C" int32_t __fastcall RuLz4DecompressSafeSsse3Asm(
    const char* src,
    char*       dst,
    int32_t     compressedSize,
    int32_t     maxDecompressedSize) noexcept;

namespace ru::frostbite {

namespace lz4_detail {

inline void Copy8(uint8_t* dst, const uint8_t* src) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, src, sizeof(v));
    std::memcpy(dst, &v, sizeof(v));
}

inline void Copy4(uint8_t* dst, const uint8_t* src) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, src, sizeof(v));
    std::memcpy(dst, &v, sizeof(v));
}

inline void Copy2(uint8_t* dst, const uint8_t* src) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, src, sizeof(v));
    std::memcpy(dst, &v, sizeof(v));
}

inline void Copy16(uint8_t* dst, const uint8_t* src) noexcept {
    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), v);
}

inline uint16_t ReadLe16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline bool ReadLengthExt(const uint8_t*& ip, const uint8_t* iend, size_t& len, size_t maxAllowed) noexcept {
    while (ip < iend) {
        const size_t s = static_cast<size_t>(*ip++);
        if (len > maxAllowed || s > maxAllowed - len) {
            return false;
        }
        len += s;
        if (s != 255u) {
            return true;
        }
    }
    return false;
}

inline void CopyOverlapShort(uint8_t* op, const uint8_t* match, size_t len) noexcept {
    for (size_t i = 0; i < len; ++i) {
        op[i] = match[i];
    }
}

inline void CopyMatchExact(uint8_t* op, const uint8_t* match, size_t offset, size_t len) noexcept {
    if (offset >= 8u) {
        while (len >= 8u) {
            Copy8(op, match);
            op += 8;
            match += 8;
            len -= 8;
        }
        for (size_t i = 0; i < len; ++i) {
            op[i] = match[i];
        }
    } else if (offset == 1u) {
        std::memset(op, *match, len);
    } else {
        CopyOverlapShort(op, match, len);
    }
}

} // namespace lz4_detail

// SSE2 LZ4 block decoder fallback matching LZ4_decompress_safe semantics.
// Returns decompressed byte count on success, or -1 on invalid/truncated input or insufficient output capacity.
inline int32_t DecompressBlockSafe(
    const char* src,
    char*       dst,
    int32_t     compressedSize,
    int32_t     maxDecompressedSize) noexcept {
    if (src == nullptr || dst == nullptr || compressedSize <= 0 || maxDecompressedSize < 0) [[unlikely]] {
        return -1;
    }

    static constexpr uint8_t kBack4[8] = { 0u, 4u, 4u, 6u, 4u, 5u, 6u, 7u };
    static constexpr uint8_t kBack8[8] = { 0u, 8u, 8u, 9u, 8u, 10u, 12u, 14u };

    const auto*       ip    = reinterpret_cast<const uint8_t*>(src);
    const auto* const iend  = ip + static_cast<size_t>(compressedSize);
    auto*             op    = reinterpret_cast<uint8_t*>(dst);
    const auto* const oend  = op + static_cast<size_t>(maxDecompressedSize);
    auto* const       obase = op;

    uint32_t token  = 0u;
    size_t   litLen = 0u;

    if (compressedSize >= 18 && maxDecompressedSize >= 64) [[likely]] {
        const uint8_t* const fastIend   = iend - 18;
        const uint8_t* const fastOend   = oend - 64;
        const uint8_t* const safeIend   = iend - 16;
        const uint8_t* const safeOend32 = oend - 32;
        const uint8_t* const safeOend16 = oend - 16;

        while (ip <= fastIend && op <= fastOend) {
            token  = static_cast<uint32_t>(*ip++);
            litLen = token >> 4;
            size_t matchLen = static_cast<size_t>(token & 0x0Fu) + 4u;

            if (litLen != 15u && matchLen != 19u) [[likely]] {
                lz4_detail::Copy16(op, ip);
                ip += litLen;
                op += litLen;

                const uint32_t offset = lz4_detail::ReadLe16(ip);
                ip += 2;
                if ((offset - 1u) >= static_cast<size_t>(op - obase)) [[unlikely]] {
                    return -1;
                }
                const uint8_t* match = op - offset;
                if (offset >= 16u) [[likely]] {
                    lz4_detail::Copy16(op, match);
                    lz4_detail::Copy2(op + 16, match + 16);
                    op += matchLen;
                    continue;
                }
                if (offset >= 8u) {
                    lz4_detail::Copy8(op, match);
                    lz4_detail::Copy8(op + 8, match + 8);
                    lz4_detail::Copy2(op + 16, match + 16);
                    op += matchLen;
                    continue;
                }
                if (offset == 1u) {
                    const __m128i fill = _mm_set1_epi8(static_cast<char>(*match));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(op), fill);
                    op[16] = *match;
                    op[17] = *match;
                    op += matchLen;
                    continue;
                }
                op[0] = match[0];
                op[1] = match[1];
                op[2] = match[2];
                op[3] = match[3];
                lz4_detail::Copy4(op + 4, op + 4 - kBack4[offset]);
                const uint8_t* m8 = op + 8 - kBack8[offset];
                lz4_detail::Copy8(op + 8, m8);
                lz4_detail::Copy8(op + 16, m8 + 8);
                op += matchLen;
                continue;
            }

            if (litLen == 15u) {
                if (!lz4_detail::ReadLengthExt(ip, iend, litLen, static_cast<size_t>(oend - op))) [[unlikely]] {
                    return -1;
                }
                if (ip + litLen > safeIend || op + litLen > safeOend32) [[unlikely]] {
                    goto safe_literals;
                }
                uint8_t* const       litEnd = op + litLen;
                const uint8_t* const nextIp = ip + litLen;
                do {
                    lz4_detail::Copy16(op, ip);
                    op += 16;
                    ip += 16;
                } while (op < litEnd);
                op = litEnd;
                ip = nextIp;
            } else {
                lz4_detail::Copy16(op, ip);
                ip += litLen;
                op += litLen;
            }

            const uint32_t offset = lz4_detail::ReadLe16(ip);
            ip += 2;
            if ((offset - 1u) >= static_cast<size_t>(op - obase)) [[unlikely]] {
                return -1;
            }
            const uint8_t* match = op - offset;

            if (matchLen == 19u) {
                if (!lz4_detail::ReadLengthExt(ip, iend, matchLen, static_cast<size_t>(oend - op))) [[unlikely]] {
                    return -1;
                }
            }
            if (op + matchLen > safeOend16) [[unlikely]] {
                lz4_detail::CopyMatchExact(op, match, offset, matchLen);
                op += matchLen;
                break;
            }

            uint8_t* const matchEnd = op + matchLen;
            if (offset >= 16u) [[likely]] {
                do {
                    lz4_detail::Copy16(op, match);
                    op += 16;
                    match += 16;
                } while (op < matchEnd);
            } else if (offset >= 8u) {
                do {
                    lz4_detail::Copy8(op, match);
                    op += 8;
                    match += 8;
                } while (op < matchEnd);
            } else if (offset == 1u) {
                const __m128i fill = _mm_set1_epi8(static_cast<char>(*match));
                do {
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(op), fill);
                    op += 16;
                } while (op < matchEnd);
            } else {
                op[0] = match[0];
                op[1] = match[1];
                op[2] = match[2];
                op[3] = match[3];
                lz4_detail::Copy4(op + 4, op + 4 - kBack4[offset]);
                match = op + 8 - kBack8[offset];
                op += 8;
                while (op < matchEnd) {
                    lz4_detail::Copy8(op, match);
                    op += 8;
                    match += 8;
                }
            }
            op = matchEnd;
        }
    }

    // Exact bounded tail loop (handles final literal-only sequence and sequences near buffer ends).
    while (ip < iend) {
        token  = static_cast<uint32_t>(*ip++);
        litLen = token >> 4;
        if (litLen == 15u) {
            if (!lz4_detail::ReadLengthExt(ip, iend, litLen, static_cast<size_t>(oend - op))) {
                return -1;
            }
        }

    safe_literals:
        if (litLen > static_cast<size_t>(iend - ip) || litLen > static_cast<size_t>(oend - op)) {
            return -1;
        }
        if (litLen != 0u) {
            std::memcpy(op, ip, litLen);
            ip += litLen;
            op += litLen;
        }
        if (ip == iend) {
            break;
        }
        if (static_cast<size_t>(iend - ip) < 2u) {
            return -1;
        }

        const uint32_t offset = lz4_detail::ReadLe16(ip);
        ip += 2;
        if ((offset - 1u) >= static_cast<size_t>(op - obase)) {
            return -1;
        }
        const uint8_t* match = op - offset;
        size_t matchLen = static_cast<size_t>(token & 0x0Fu) + 4u;
        if (matchLen == 19u) {
            if (!lz4_detail::ReadLengthExt(ip, iend, matchLen, static_cast<size_t>(oend - op))) {
                return -1;
            }
        }
        if (matchLen > static_cast<size_t>(oend - op)) {
            return -1;
        }
        lz4_detail::CopyMatchExact(op, match, offset, matchLen);
        op += matchLen;
    }

    return static_cast<int32_t>(op - obase);
}

// Replaces NFS14.exe's stock LZ4 block decompressor (MASM SSSE3 or SSE2 fallback)
// and parallelizes multi-block CasDecompressJob::runSync batches.
void InstallLz4FastDecoder();

} // namespace ru::frostbite
