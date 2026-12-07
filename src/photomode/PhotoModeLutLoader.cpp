// SPDX-License-Identifier: MIT
#include "photomode/PhotoModeLutLoader.h"

#include "core/Logger.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <exception>
#include <string>
#include <string_view>
#include <vector>

namespace ru::photomode {
namespace {

struct ShippedLutDesc {
    const char* displayName;
    const char* assetPath;
};

// All 20 shipped Redview County 3D LUTs verified in Data\Win32\Levels\HP2\HP2.toc & HP2.sb.
constexpr std::array<ShippedLutDesc, kShippedLutCount> kShippedLuts = {{
    {"Coastal Midday",     "levels/hp2/lighting/ves_costal/lut_costal_midday"},
    {"Coastal Night",      "levels/hp2/lighting/ves_costal/lut_costal_night"},
    {"Coastal Sunrise",    "levels/hp2/lighting/ves_costal/lut_costal_sunrise"},
    {"Coastal Sunset",     "levels/hp2/lighting/ves_costal/lut_costal_sunset"},
    {"Coastal Dawn",       "levels/hp2/lighting/ves_costal/lut_costal_twilightdawn"},
    {"Coastal Storm Dusk", "levels/hp2/lighting/ves_costal/lut_costal_twilightdusk_strom"},
    {"Desert Morning",     "levels/hp2/lighting/ves_desert/lut_desert_morning"},
    {"Desert Midday",      "levels/hp2/lighting/ves_desert/lut_desert_midday"},
    {"Desert Evening",     "levels/hp2/lighting/ves_desert/lut_desert_evening"},
    {"Desert Sunrise",     "levels/hp2/lighting/ves_desert/lut_desert_sunrise"},
    {"Desert Sunset",      "levels/hp2/lighting/ves_desert/lut_desert_sunset"},
    {"Desert Dusk",        "levels/hp2/lighting/ves_desert/lut_desert_twilightdusk"},
    {"Desert Night",       "levels/hp2/lighting/ves_desert/lut_desert_night"},
    {"Forest Midday",      "levels/hp2/lighting/ves_forest/lut_forest_midday"},
    {"Forest Night",       "levels/hp2/lighting/ves_forest/lut_forest_night"},
    {"Mountain Morning",   "levels/hp2/lighting/ves_mountain/lut_mountain_morning"},
    {"Mountain Midday",    "levels/hp2/lighting/ves_mountain/lut_mountain_midday"},
    {"Mountain Evening",   "levels/hp2/lighting/ves_mountain/lut_mountain_evening"},
    {"Mountain Sunrise",   "levels/hp2/lighting/ves_mountain/lut_mountain_sunrise"},
    {"Mountain Dusk",      "levels/hp2/lighting/ves_mountain/lut_mountain_twilightdusk"},
}};

struct alignas(16) SentinelLutKey {
    uint64_t magic;
    uint32_t slotIndex; // 0..19
    uint32_t reserved;
};

constexpr uint64_t kSentinelMagic = 0x52554C5554334430ULL; // "RULUT3D0"

SentinelLutKey g_sentinelKeys[kShippedLutCount] = {
    {kSentinelMagic,  0, 0}, {kSentinelMagic,  1, 0}, {kSentinelMagic,  2, 0}, {kSentinelMagic,  3, 0},
    {kSentinelMagic,  4, 0}, {kSentinelMagic,  5, 0}, {kSentinelMagic,  6, 0}, {kSentinelMagic,  7, 0},
    {kSentinelMagic,  8, 0}, {kSentinelMagic,  9, 0}, {kSentinelMagic, 10, 0}, {kSentinelMagic, 11, 0},
    {kSentinelMagic, 12, 0}, {kSentinelMagic, 13, 0}, {kSentinelMagic, 14, 0}, {kSentinelMagic, 15, 0},
    {kSentinelMagic, 16, 0}, {kSentinelMagic, 17, 0}, {kSentinelMagic, 18, 0}, {kSentinelMagic, 19, 0},
};

SRWLOCK g_lutLoaderLock = SRWLOCK_INIT;
std::atomic<bool> g_loadAttempted{false};
std::atomic<int>  g_loadedCount{0};

// Immutable pixel storage pointers per slot (each points to a 131,072-byte 32x32x32 RGBA8 cube).
// Written once under g_lutLoaderLock before publishing with release semantics.
std::atomic<const uint8_t*> g_lutPixels[kShippedLutCount]{};
uint8_t* g_lutSlab = nullptr; // Contiguous kShippedLutCount * kLutByteSize allocation

// ============================================================================
// Low-level Read-Only File & Binary Helpers
// ============================================================================

struct ScopedHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) : h(handle) {}
    ~ScopedHandle() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) {
            CloseHandle(h);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    ScopedHandle(ScopedHandle&& other) noexcept : h(other.h) { other.h = INVALID_HANDLE_VALUE; }
    ScopedHandle& operator=(ScopedHandle&& other) noexcept {
        if (this != &other) {
            if (h != INVALID_HANDLE_VALUE && h != nullptr) {
                CloseHandle(h);
            }
            h = other.h;
            other.h = INVALID_HANDLE_VALUE;
        }
        return *this;
    }
    bool valid() const noexcept { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

bool ReadEntireFile(const std::wstring& path, std::vector<uint8_t>& out) {
    out.clear();
    ScopedHandle fh(CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!fh.valid()) {
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(fh.h, &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > (64LL * 1024 * 1024)) {
        return false;
    }
    const size_t total = static_cast<size_t>(fileSize.QuadPart);
    out.resize(total);
    size_t readSoFar = 0;
    while (readSoFar < total) {
        const DWORD chunk = static_cast<DWORD>((std::min)(total - readSoFar, size_t{16u * 1024u * 1024u}));
        DWORD got = 0;
        if (!ReadFile(fh.h, out.data() + readSoFar, chunk, &got, nullptr) || got == 0) {
            out.clear();
            return false;
        }
        readSoFar += got;
    }
    return true;
}

bool ReadFileSlice(HANDLE h, uint64_t offset, uint32_t size, std::vector<uint8_t>& out) {
    out.resize(size);
    if (size == 0) {
        return true;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        out.clear();
        return false;
    }
    size_t readSoFar = 0;
    while (readSoFar < size) {
        DWORD got = 0;
        if (!ReadFile(h, out.data() + readSoFar, static_cast<DWORD>(size - readSoFar), &got, nullptr) || got == 0) {
            out.clear();
            return false;
        }
        readSoFar += got;
    }
    return true;
}

std::wstring GetGameRootDirectory() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    std::wstring exePath(buf, len);
    const size_t slash = exePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    return exePath.substr(0, slash);
}

bool DirectoryExistsW(const std::wstring& path) noexcept {
    if (path.empty()) {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u);
}

bool EqualsIgnoreCaseWide(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(static_cast<wint_t>(a[i])) != std::towlower(static_cast<wint_t>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::wstring ResolveCustomDataPathArg(const std::wstring& gameRoot) {
    const wchar_t* cmd = GetCommandLineW();
    if (cmd == nullptr || *cmd == L'\0') {
        return {};
    }

    auto readToken = [](const wchar_t*& p, std::wstring& outTok) -> bool {
        outTok.clear();
        while (*p == L' ' || *p == L'\t') {
            ++p;
        }
        if (*p == L'\0') {
            return false;
        }
        bool inQuotes = false;
        while (*p != L'\0') {
            const wchar_t ch = *p++;
            if (ch == L'"') {
                inQuotes = !inQuotes;
            } else if (!inQuotes && (ch == L' ' || ch == L'\t')) {
                break;
            } else {
                outTok.push_back(ch);
            }
        }
        return true;
    };

    const wchar_t* p = cmd;
    std::wstring tok;
    std::wstring foundArg;
    // Skip executable token (token 0) before scanning options.
    (void)readToken(p, tok);
    while (readToken(p, tok)) {
        if (EqualsIgnoreCaseWide(tok, L"-dataPath")) {
            std::wstring nextTok;
            if (readToken(p, nextTok) && !nextTok.empty()) {
                foundArg = std::move(nextTok);
            }
        } else if (tok.size() > 10 && EqualsIgnoreCaseWide(std::wstring_view(tok.data(), 10), L"-dataPath=")) {
            foundArg.assign(tok.substr(10));
        }
    }

    while (!foundArg.empty() && (foundArg.back() == L'\\' || foundArg.back() == L'/')) {
        foundArg.pop_back();
    }
    if (foundArg.empty()) {
        return {};
    }

    const bool isAbsolute =
        (foundArg.size() >= 2 && foundArg[1] == L':') ||
        (foundArg.size() >= 2 && (foundArg[0] == L'\\' || foundArg[0] == L'/'));
    std::wstring resolved = isAbsolute ? std::move(foundArg) : (gameRoot + L"\\" + foundArg);
    while (!resolved.empty() && (resolved.back() == L'\\' || resolved.back() == L'/')) {
        resolved.pop_back();
    }
    return DirectoryExistsW(resolved) ? resolved : std::wstring{};
}

inline uint32_t ReadLE32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint64_t ReadLE64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint16_t ReadLE16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t ReadBE32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

inline uint16_t ReadBE16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool ContainsIgnoreCaseAscii(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(haystack[i + j])) !=
                std::tolower(static_cast<unsigned char>(needle[j]))) {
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

// ============================================================================
// Minimal Frostbite 3 DbObject Reader (Zero External Dependencies)
// ============================================================================

struct ByteCursor {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;

    bool has(size_t n) const noexcept { return n <= size && pos <= size - n; }

    bool readU8(uint8_t& out) noexcept {
        if (!has(1)) return false;
        out = data[pos++];
        return true;
    }

    bool readULEB128(uint64_t& out) noexcept {
        out = 0;
        unsigned shift = 0;
        while (true) {
            uint8_t b = 0;
            if (!readU8(b) || shift >= 63) return false;
            out |= static_cast<uint64_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) return true;
            shift += 7;
        }
    }

    bool readCString(std::string_view& out) noexcept {
        const size_t start = pos;
        while (pos < size && data[pos] != 0) {
            ++pos;
        }
        if (pos >= size) return false;
        out = std::string_view(reinterpret_cast<const char*>(data + start), pos - start);
        ++pos; // consume NUL
        return true;
    }

    bool skip(size_t n) noexcept {
        if (!has(n)) return false;
        pos += n;
        return true;
    }
};

struct DbFieldHeader {
    uint8_t tag = 0;
    std::string_view name;
};

bool ReadDbFieldHeader(ByteCursor& c, DbFieldHeader& hdr) noexcept {
    uint8_t b = 0;
    if (!c.readU8(b)) return false;
    hdr.tag = static_cast<uint8_t>(b & 0x1Fu);
    hdr.name = {};
    if (hdr.tag == 0) {
        return true;
    }
    const bool hasName = (b & 0x80u) == 0;
    if (hasName) {
        if (!c.readCString(hdr.name)) return false;
    }
    return true;
}

bool SkipDbValue(ByteCursor& c, uint8_t tag) noexcept {
    switch (tag) {
        case 0:  return true;
        case 1:  // list
        case 2:  // object
        case 7:  // string
        case 19: // byte array
        {
            uint64_t len = 0;
            if (!c.readULEB128(len) || len > c.size) return false;
            return c.skip(static_cast<size_t>(len));
        }
        case 6:  return c.skip(1);  // bool
        case 8:  return c.skip(4);  // int32
        case 9:  return c.skip(8);  // int64
        case 10: return c.skip(4);  // float32
        case 11: return c.skip(8);  // float64
        case 15: return c.skip(16); // guid
        case 16: return c.skip(20); // sha1
        default: return false;
    }
}

bool ReadDbStringValue(ByteCursor& c, std::string_view& out) noexcept {
    uint64_t len = 0;
    if (!c.readULEB128(len) || !c.has(static_cast<size_t>(len))) return false;
    const size_t n = static_cast<size_t>(len);
    size_t strLen = n;
    while (strLen > 0 && c.data[c.pos + strLen - 1] == 0) {
        --strLen;
    }
    out = std::string_view(reinterpret_cast<const char*>(c.data + c.pos), strLen);
    c.pos += n;
    return true;
}

bool ReadDbIntValue(ByteCursor& c, uint8_t tag, uint64_t& out) noexcept {
    if (tag == 8) {
        if (!c.has(4)) return false;
        out = static_cast<uint64_t>(ReadLE32(c.data + c.pos));
        c.pos += 4;
        return true;
    }
    if (tag == 9) {
        if (!c.has(8)) return false;
        out = ReadLE64(c.data + c.pos);
        c.pos += 8;
        return true;
    }
    return false;
}

// ============================================================================
// Embedded Bounds-Checked LZ4 + Frostbite CAS Block Reader
// ============================================================================

bool DecompressLz4Block(
    const uint8_t* src,
    size_t srcSize,
    std::vector<uint8_t>& dst,
    size_t expectedOutputSize) {
    if (expectedOutputSize == 0 || expectedOutputSize > (16u * 1024u * 1024u)) {
        return false;
    }
    const size_t dstStart = dst.size();
    dst.reserve(dstStart + expectedOutputSize);
    size_t i = 0;
    while (i < srcSize) {
        const uint8_t token = src[i++];
        const size_t remBeforeLit = expectedOutputSize - (dst.size() - dstStart);
        size_t litLen = static_cast<size_t>(token >> 4);
        if (litLen > remBeforeLit) return false;
        if (litLen == 15) {
            while (true) {
                if (i >= srcSize) return false;
                const uint8_t b = src[i++];
                if (b > remBeforeLit - litLen) return false;
                litLen += b;
                if (b != 255) break;
            }
        }
        if (litLen > srcSize - i || litLen > remBeforeLit) return false;
        dst.insert(dst.end(), src + i, src + i + litLen);
        i += litLen;
        if (i >= srcSize) {
            break;
        }
        if (srcSize - i < 2) return false;
        const size_t offset = static_cast<size_t>(src[i]) | (static_cast<size_t>(src[i + 1]) << 8);
        i += 2;
        const size_t produced = dst.size() - dstStart;
        if (offset == 0 || offset > produced) return false;

        const size_t remForMatch = expectedOutputSize - produced;
        size_t matchLen = static_cast<size_t>(token & 0x0Fu) + 4u;
        if (matchLen > remForMatch) return false;
        if ((token & 0x0Fu) == 15u) {
            while (true) {
                if (i >= srcSize) return false;
                const uint8_t b = src[i++];
                if (b > remForMatch - matchLen) return false;
                matchLen += b;
                if (b != 255) break;
            }
        }
        // Copy byte-by-byte to support overlapping LZ4 matches (offset < matchLen).
        const size_t matchPos = dst.size() - offset;
        for (size_t j = 0; j < matchLen; ++j) {
            dst.push_back(dst[matchPos + j]);
        }
    }
    return (dst.size() - dstStart) == expectedOutputSize;
}

bool DecompressCasBlocks(
    const uint8_t* raw,
    size_t rawSize,
    std::vector<uint8_t>& out,
    size_t maxAllowedBytes) {
    out.clear();
    size_t pos = 0;
    while (pos < rawSize) {
        if (rawSize - pos < 8) {
            return false;
        }
        const uint32_t uncompSize = ReadBE32(raw + pos);
        const uint16_t compType   = ReadBE16(raw + pos + 4);
        const uint16_t compSize   = ReadBE16(raw + pos + 6);
        pos += 8;

        if (uncompSize > maxAllowedBytes || out.size() > maxAllowedBytes - uncompSize) {
            return false;
        }

        const uint8_t codec = static_cast<uint8_t>((compType >> 8) & 0x7Fu);
        if (codec == 0x00) {
            // Uncompressed CAS block (0x0070 / 0x0071 / 0x0000)
            if (uncompSize > rawSize - pos) {
                return false;
            }
            out.insert(out.end(), raw + pos, raw + pos + uncompSize);
            pos += uncompSize;
        } else if (codec == 0x09) {
            // LZ4 CAS block (0x0970)
            if (compSize > rawSize - pos) {
                return false;
            }
            if (!DecompressLz4Block(raw + pos, compSize, out, uncompSize)) {
                return false;
            }
            pos += compSize;
        } else {
            ru::log::Warn(
                "PhotoModeLutLoader: unsupported CAS compression codec 0x%02X (compType=0x%04X).",
                static_cast<unsigned>(codec), static_cast<unsigned>(compType));
            return false;
        }
    }
    return !out.empty();
}

// ============================================================================
// HP2.toc / HP2.sb / cas.cat Resolution Structures
// ============================================================================

using Sha1 = std::array<uint8_t, 20>;
using Guid = std::array<uint8_t, 16>;

struct TocBundleEntry {
    std::string id;
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct BundleChunkEntry {
    Guid id{};
    Sha1 sha1{};
};

struct PendingLutRecord {
    bool foundInBundle = false;
    Sha1 resSha1{};
    std::vector<BundleChunkEntry> bundleChunks;

    bool hasResCasLoc = false;
    uint32_t resTierIdx = 0;
    uint32_t resOffset = 0;
    uint32_t resSize = 0;
    uint32_t resCasIndex = 0;

    bool hasChunkSha1 = false;
    Sha1 chunkSha1{};

    bool hasChunkCasLoc = false;
    uint32_t chunkTierIdx = 0;
    uint32_t chunkOffset = 0;
    uint32_t chunkSize = 0;
    uint32_t chunkCasIndex = 0;
};

bool ParseHp2TocBundles(const std::wstring& tocPath, std::vector<TocBundleEntry>& outBundles) {
    outBundles.clear();
    std::vector<uint8_t> raw;
    if (!ReadEntireFile(tocPath, raw)) {
        return false;
    }
    // Frostbite 3 XOR-obfuscated TOC: magic 0x03CED100, key[257] at 0x128..0x228, payload at 0x22C.
    if (raw.size() <= 0x22Cu || ReadLE32(raw.data()) != 0x03CED100u) {
        return false;
    }
    const uint8_t* key = raw.data() + 0x128;
    const size_t payloadSize = raw.size() - 0x22Cu;
    std::vector<uint8_t> dec(payloadSize);
    for (size_t i = 0; i < payloadSize; ++i) {
        dec[i] = static_cast<uint8_t>(raw[0x22Cu + i] ^ key[i % 257u]);
    }

    ByteCursor root{dec.data(), dec.size(), 0};
    DbFieldHeader rootHdr{};
    if (!ReadDbFieldHeader(root, rootHdr) || rootHdr.tag != 2) {
        return false;
    }
    uint64_t rootLen = 0;
    if (!root.readULEB128(rootLen) || !root.has(static_cast<size_t>(rootLen))) {
        return false;
    }
    const size_t rootEnd = root.pos + static_cast<size_t>(rootLen);

    while (root.pos < rootEnd) {
        DbFieldHeader fld{};
        if (!ReadDbFieldHeader(root, fld)) return false;
        if (fld.tag == 0) break;

        if (fld.tag == 1 && fld.name == "bundles") {
            uint64_t listLen = 0;
            if (!root.readULEB128(listLen) || !root.has(static_cast<size_t>(listLen))) return false;
            const size_t listEnd = root.pos + static_cast<size_t>(listLen);
            while (root.pos < listEnd) {
                DbFieldHeader item{};
                if (!ReadDbFieldHeader(root, item)) return false;
                if (item.tag == 0) break;
                if (item.tag != 2) {
                    if (!SkipDbValue(root, item.tag)) return false;
                    continue;
                }
                uint64_t objLen = 0;
                if (!root.readULEB128(objLen) || !root.has(static_cast<size_t>(objLen))) return false;
                const size_t objEnd = root.pos + static_cast<size_t>(objLen);
                TocBundleEntry entry{};
                while (root.pos < objEnd) {
                    DbFieldHeader bf{};
                    if (!ReadDbFieldHeader(root, bf)) return false;
                    if (bf.tag == 0) break;
                    if (bf.tag == 7 && bf.name == "id") {
                        std::string_view idView;
                        if (!ReadDbStringValue(root, idView)) return false;
                        entry.id.assign(idView.data(), idView.size());
                    } else if ((bf.tag == 8 || bf.tag == 9) && bf.name == "offset") {
                        if (!ReadDbIntValue(root, bf.tag, entry.offset)) return false;
                    } else if ((bf.tag == 8 || bf.tag == 9) && bf.name == "size") {
                        if (!ReadDbIntValue(root, bf.tag, entry.size)) return false;
                    } else {
                        if (!SkipDbValue(root, bf.tag)) return false;
                    }
                }
                root.pos = objEnd;
                if (!entry.id.empty() && entry.size > 0) {
                    outBundles.push_back(std::move(entry));
                }
            }
            root.pos = listEnd;
        } else {
            if (!SkipDbValue(root, fld.tag)) return false;
        }
    }
    return !outBundles.empty();
}

int MatchShippedLutIndex(std::string_view assetName) noexcept {
    for (int i = 0; i < kShippedLutCount; ++i) {
        if (EqualsIgnoreCaseAscii(assetName, kShippedLuts[static_cast<size_t>(i)].assetPath)) {
            return i;
        }
    }
    return -1;
}

void InspectBundleDbObject(
    const uint8_t* buf,
    size_t len,
    std::array<PendingLutRecord, kShippedLutCount>& records) {
    ByteCursor c{buf, len, 0};
    DbFieldHeader rootHdr{};
    if (!ReadDbFieldHeader(c, rootHdr) || rootHdr.tag != 2) {
        return;
    }
    uint64_t objLen = 0;
    if (!c.readULEB128(objLen) || !c.has(static_cast<size_t>(objLen))) {
        return;
    }
    const size_t objEnd = c.pos + static_cast<size_t>(objLen);

    struct MatchedRes {
        int lutIdx;
        Sha1 sha1;
    };
    std::vector<MatchedRes> matchedRes;
    std::vector<BundleChunkEntry> chunks;

    while (c.pos < objEnd) {
        DbFieldHeader fld{};
        if (!ReadDbFieldHeader(c, fld)) return;
        if (fld.tag == 0) break;

        if (fld.tag == 1 && fld.name == "res") {
            uint64_t listLen = 0;
            if (!c.readULEB128(listLen) || !c.has(static_cast<size_t>(listLen))) return;
            const size_t listEnd = c.pos + static_cast<size_t>(listLen);
            while (c.pos < listEnd) {
                DbFieldHeader item{};
                if (!ReadDbFieldHeader(c, item)) return;
                if (item.tag == 0) break;
                if (item.tag != 2) {
                    if (!SkipDbValue(c, item.tag)) return;
                    continue;
                }
                uint64_t itemLen = 0;
                if (!c.readULEB128(itemLen) || !c.has(static_cast<size_t>(itemLen))) return;
                const size_t itemEnd = c.pos + static_cast<size_t>(itemLen);
                std::string_view resName;
                Sha1 sha1{};
                bool hasSha1 = false;
                while (c.pos < itemEnd) {
                    DbFieldHeader rf{};
                    if (!ReadDbFieldHeader(c, rf)) return;
                    if (rf.tag == 0) break;
                    if (rf.tag == 7 && rf.name == "name") {
                        if (!ReadDbStringValue(c, resName)) return;
                    } else if (rf.tag == 16 && rf.name == "sha1") {
                        if (!c.has(20)) return;
                        std::memcpy(sha1.data(), c.data + c.pos, 20);
                        c.pos += 20;
                        hasSha1 = true;
                    } else {
                        if (!SkipDbValue(c, rf.tag)) return;
                    }
                }
                c.pos = itemEnd;
                if (hasSha1 && !resName.empty()) {
                    const int idx = MatchShippedLutIndex(resName);
                    if (idx >= 0 && !records[static_cast<size_t>(idx)].foundInBundle) {
                        matchedRes.push_back({idx, sha1});
                    }
                }
            }
            c.pos = listEnd;
        } else if (fld.tag == 1 && fld.name == "chunks") {
            uint64_t listLen = 0;
            if (!c.readULEB128(listLen) || !c.has(static_cast<size_t>(listLen))) return;
            const size_t listEnd = c.pos + static_cast<size_t>(listLen);
            while (c.pos < listEnd) {
                DbFieldHeader item{};
                if (!ReadDbFieldHeader(c, item)) return;
                if (item.tag == 0) break;
                if (item.tag != 2) {
                    if (!SkipDbValue(c, item.tag)) return;
                    continue;
                }
                uint64_t itemLen = 0;
                if (!c.readULEB128(itemLen) || !c.has(static_cast<size_t>(itemLen))) return;
                const size_t itemEnd = c.pos + static_cast<size_t>(itemLen);
                BundleChunkEntry ce{};
                bool hasId = false;
                bool hasSha = false;
                while (c.pos < itemEnd) {
                    DbFieldHeader cf{};
                    if (!ReadDbFieldHeader(c, cf)) return;
                    if (cf.tag == 0) break;
                    if (cf.tag == 15 && cf.name == "id") {
                        if (!c.has(16)) return;
                        std::memcpy(ce.id.data(), c.data + c.pos, 16);
                        c.pos += 16;
                        hasId = true;
                    } else if (cf.tag == 16 && cf.name == "sha1") {
                        if (!c.has(20)) return;
                        std::memcpy(ce.sha1.data(), c.data + c.pos, 20);
                        c.pos += 20;
                        hasSha = true;
                    } else {
                        if (!SkipDbValue(c, cf.tag)) return;
                    }
                }
                c.pos = itemEnd;
                if (hasId && hasSha) {
                    chunks.push_back(ce);
                }
            }
            c.pos = listEnd;
        } else {
            if (!SkipDbValue(c, fld.tag)) return;
        }
    }

    for (const MatchedRes& m : matchedRes) {
        auto& rec = records[static_cast<size_t>(m.lutIdx)];
        if (!rec.foundInBundle) {
            rec.foundInBundle = true;
            rec.resSha1 = m.sha1;
            rec.bundleChunks = chunks;
        }
    }
}

// Single-pass linear scan of Frostbite cas.cat (32-byte entries after 16-byte "NyanNyanNyanNyan" header).
// NOTE: Verified empirically on NFS Rivals that cas.cat is NOT sorted by SHA-1; a single pass over
// the 2.9 MB file matches all 20 SHA-1 targets in < 1 ms without sorting overhead.
void ResolveSha1sInCatalog(
    const std::vector<uint8_t>& catBytes,
    uint32_t tierIdx,
    bool matchChunks,
    std::array<PendingLutRecord, kShippedLutCount>& records) noexcept {
    constexpr char kCatMagic[16] = {
        'N','y','a','n','N','y','a','n','N','y','a','n','N','y','a','n'
    };
    if (catBytes.size() < 48 || std::memcmp(catBytes.data(), kCatMagic, 16) != 0) {
        return;
    }

    // Build compact index of still-unresolved slots to make inner loop branch-light.
    int unresolved[kShippedLutCount]{};
    int unresolvedCount = 0;
    for (int i = 0; i < kShippedLutCount; ++i) {
        const auto& r = records[static_cast<size_t>(i)];
        if (!matchChunks) {
            if (r.foundInBundle && !r.hasResCasLoc) {
                unresolved[unresolvedCount++] = i;
            }
        } else {
            if (r.hasChunkSha1 && !r.hasChunkCasLoc) {
                unresolved[unresolvedCount++] = i;
            }
        }
    }
    if (unresolvedCount == 0) {
        return;
    }

    const size_t entryCount = (catBytes.size() - 16u) / 32u;
    const uint8_t* ptr = catBytes.data() + 16u;
    for (size_t e = 0; e < entryCount && unresolvedCount > 0; ++e, ptr += 32u) {
        for (int u = 0; u < unresolvedCount; ) {
            const int idx = unresolved[u];
            auto& r = records[static_cast<size_t>(idx)];
            const Sha1& target = matchChunks ? r.chunkSha1 : r.resSha1;
            if (ptr[0] == target[0] && std::memcmp(ptr, target.data(), 20) == 0) {
                const uint32_t offset = ReadLE32(ptr + 20);
                const uint32_t size   = ReadLE32(ptr + 24);
                const uint32_t casIdx = ReadLE32(ptr + 28);
                if (!matchChunks) {
                    r.hasResCasLoc = true;
                    r.resTierIdx   = tierIdx;
                    r.resOffset    = offset;
                    r.resSize      = size;
                    r.resCasIndex  = casIdx;
                } else {
                    r.hasChunkCasLoc = true;
                    r.chunkTierIdx   = tierIdx;
                    r.chunkOffset    = offset;
                    r.chunkSize      = size;
                    r.chunkCasIndex  = casIdx;
                }
                unresolved[u] = unresolved[--unresolvedCount];
                // Keep scanning u in case two LUTs share an identical SHA-1 (e.g., Coastal/Forest Night).
            } else {
                ++u;
            }
        }
    }
}

struct DataTier {
    std::wstring dataRoot;
    std::vector<uint8_t> catBytes;
    bool hasCat = false;
};

struct CasFilePool {
    struct Entry {
        uint32_t tierIdx = 0;
        uint32_t casIdx  = 0;
        ScopedHandle handle;
    };
    const std::vector<DataTier>* tiers = nullptr;
    std::vector<Entry> openFiles;

    HANDLE get(uint32_t tierIdx, uint32_t casIdx) {
        if (tiers == nullptr || tierIdx >= tiers->size()) {
            return INVALID_HANDLE_VALUE;
        }
        for (auto& e : openFiles) {
            if (e.tierIdx == tierIdx && e.casIdx == casIdx) {
                return e.handle.h;
            }
        }
        wchar_t rel[32]{};
        std::swprintf(rel, std::size(rel), L"\\cas_%02u.cas", casIdx);
        const std::wstring fullPath = (*tiers)[tierIdx].dataRoot + rel;
        ScopedHandle fh(CreateFileW(
            fullPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!fh.valid()) {
            return INVALID_HANDLE_VALUE;
        }
        HANDLE rawH = fh.h;
        openFiles.push_back({tierIdx, casIdx, std::move(fh)});
        return rawH;
    }
};

int LoadShippedLutsInternal() noexcept {
    try {
        const ULONGLONG tStart = GetTickCount64();
        const std::wstring gameRoot = GetGameRootDirectory();
        if (gameRoot.empty()) {
            ru::log::Error("PhotoModeLutLoader: failed to determine game root directory.");
            return 0;
        }

        // Priority order:
        //   Tier 2 (optional): Frosty -dataPath <dir>
        //   Tier 1 (optional): <gameRoot>\Update\Patch\Data
        //   Tier 0 (base):     <gameRoot>\Data
        std::vector<DataTier> tiers;
        auto pushUniqueTier = [&](const std::wstring& dir) {
            if (!DirectoryExistsW(dir)) {
                return;
            }
            for (const auto& t : tiers) {
                if (EqualsIgnoreCaseWide(t.dataRoot, dir)) {
                    return;
                }
            }
            tiers.push_back({dir, {}, false});
        };

        const std::wstring customDataPath = ResolveCustomDataPathArg(gameRoot);
        if (!customDataPath.empty()) {
            pushUniqueTier(customDataPath);
        }
        pushUniqueTier(gameRoot + L"\\Update\\Patch\\Data");
        pushUniqueTier(gameRoot + L"\\Data");

        if (tiers.empty()) {
            ru::log::Error("PhotoModeLutLoader: no Data directories found under game root.");
            return 0;
        }

        std::array<PendingLutRecord, kShippedLutCount> records{};
        std::vector<TocBundleEntry> bundles;
        std::vector<uint8_t> bundleBuf;
        int bundlesFound = 0;

        for (const DataTier& tier : tiers) {
            const std::wstring tocPath = tier.dataRoot + L"\\Win32\\Levels\\HP2\\HP2.toc";
            const std::wstring sbPath  = tier.dataRoot + L"\\Win32\\Levels\\HP2\\HP2.sb";
            if (!ParseHp2TocBundles(tocPath, bundles)) {
                continue;
            }
            ScopedHandle sbFile(CreateFileW(
                sbPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (!sbFile.valid()) {
                continue;
            }

            // Walk only ves_* / costal_* biome lighting bundles (~44 of 337 bundles).
            for (const TocBundleEntry& b : bundles) {
                if (!ContainsIgnoreCaseAscii(b.id, "ves_") && !ContainsIgnoreCaseAscii(b.id, "costal_")) {
                    continue;
                }
                if (b.size == 0 || b.size > (4u * 1024u * 1024u)) {
                    continue;
                }
                if (!ReadFileSlice(sbFile.h, b.offset, static_cast<uint32_t>(b.size), bundleBuf)) {
                    continue;
                }
                InspectBundleDbObject(bundleBuf.data(), bundleBuf.size(), records);

                bundlesFound = 0;
                for (const auto& r : records) {
                    if (r.foundInBundle) ++bundlesFound;
                }
                if (bundlesFound == kShippedLutCount) {
                    break;
                }
            }
            if (bundlesFound == kShippedLutCount) {
                break;
            }
        }

        if (bundlesFound == 0) {
            ru::log::Error("PhotoModeLutLoader: no shipped ves_* LUT entries found in HP2.sb.");
            return 0;
        }

        // Load cas.cat across available tiers (highest priority first: -dataPath -> Update\Patch\Data -> Data).
        bool anyCat = false;
        for (DataTier& tier : tiers) {
            tier.hasCat = ReadEntireFile(tier.dataRoot + L"\\cas.cat", tier.catBytes);
            if (tier.hasCat) {
                anyCat = true;
            }
        }
        if (!anyCat) {
            ru::log::Error("PhotoModeLutLoader: failed to read cas.cat from any Data tier.");
            return 0;
        }

        // Pass 1: resolve TextureResource header SHA-1s across tiers in priority order.
        for (uint32_t ti = 0; ti < static_cast<uint32_t>(tiers.size()); ++ti) {
            if (tiers[ti].hasCat) {
                ResolveSha1sInCatalog(tiers[ti].catBytes, ti, false, records);
            }
        }

        CasFilePool casPool{&tiers, {}};
        std::vector<uint8_t> casRaw;
        std::vector<uint8_t> texHeader;

        // Decompress each 128-byte Frostbite TextureResource header and extract chunk GUID (+0x1C..+0x2B).
        for (int i = 0; i < kShippedLutCount; ++i) {
            auto& r = records[static_cast<size_t>(i)];
            if (!r.hasResCasLoc || r.resSize == 0 || r.resSize > (64u * 1024u)) {
                continue;
            }
            HANDLE casH = casPool.get(r.resTierIdx, r.resCasIndex);
            if (casH == INVALID_HANDLE_VALUE) {
                continue;
            }
            if (!ReadFileSlice(casH, r.resOffset, r.resSize, casRaw)) {
                continue;
            }
            if (!DecompressCasBlocks(casRaw.data(), casRaw.size(), texHeader, 4096u)) {
                continue;
            }
            // Verified NFS14 TextureResource layout (128 bytes):
            //   +0x04 u32 type      == 2 (TextureType_3d)
            //   +0x08 u32 pixelFmt  == 11 (RGBA8)
            //   +0x10 u16 width     == 32
            //   +0x12 u16 height    == 32
            //   +0x14 u16 depth     == 32
            //   +0x1C u8[16] chunkId
            //   +0x2C u32 mip0Size  == 131072 (32*32*32*4)
            if (texHeader.size() < 0x30u) {
                continue;
            }
            const uint32_t texType  = ReadLE32(texHeader.data() + 0x04);
            const uint32_t pixelFmt = ReadLE32(texHeader.data() + 0x08);
            const uint16_t width    = ReadLE16(texHeader.data() + 0x10);
            const uint16_t height   = ReadLE16(texHeader.data() + 0x12);
            const uint16_t depth    = ReadLE16(texHeader.data() + 0x14);
            const uint32_t mip0Size = ReadLE32(texHeader.data() + 0x2C);
            if (texType != 2u || pixelFmt != 11u ||
                width != kLutDimension || height != kLutDimension || depth != kLutDimension ||
                mip0Size != kLutByteSize) {
                ru::log::Warn(
                    "PhotoModeLutLoader: unexpected TextureResource header for '%s' (type=%u fmt=%u %ux%ux%u mip0=%u).",
                    kShippedLuts[static_cast<size_t>(i)].displayName,
                    texType, pixelFmt, width, height, depth, mip0Size);
                continue;
            }

            Guid chunkId{};
            std::memcpy(chunkId.data(), texHeader.data() + 0x1C, 16);
            for (const BundleChunkEntry& ce : r.bundleChunks) {
                if (ce.id == chunkId) {
                    r.chunkSha1 = ce.sha1;
                    r.hasChunkSha1 = true;
                    break;
                }
            }
        }

        // Pass 2: resolve the 32x32x32 RGBA8 pixel chunk SHA-1s across tiers in priority order.
        for (uint32_t ti = 0; ti < static_cast<uint32_t>(tiers.size()); ++ti) {
            if (tiers[ti].hasCat) {
                ResolveSha1sInCatalog(tiers[ti].catBytes, ti, true, records);
            }
        }

        // Allocate one contiguous 20 * 128 KB (~2.5 MB) immutable slab for all 20 shipped LUT cubes.
        if (g_lutSlab == nullptr) {
            g_lutSlab = static_cast<uint8_t*>(
                VirtualAlloc(nullptr, static_cast<size_t>(kShippedLutCount) * kLutByteSize,
                             MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            if (g_lutSlab == nullptr) {
                ru::log::Error("PhotoModeLutLoader: VirtualAlloc failed for 2.5 MB LUT slab.");
                return 0;
            }
        }

        int loadedCount = 0;
        std::vector<uint8_t> cubePixels;
        for (int i = 0; i < kShippedLutCount; ++i) {
            auto& r = records[static_cast<size_t>(i)];
            if (!r.hasChunkCasLoc || r.chunkSize == 0 || r.chunkSize > (512u * 1024u)) {
                continue;
            }
            HANDLE casH = casPool.get(r.chunkTierIdx, r.chunkCasIndex);
            if (casH == INVALID_HANDLE_VALUE) {
                continue;
            }
            if (!ReadFileSlice(casH, r.chunkOffset, r.chunkSize, casRaw)) {
                continue;
            }
            if (!DecompressCasBlocks(casRaw.data(), casRaw.size(), cubePixels, kLutByteSize) ||
                cubePixels.size() != kLutByteSize) {
                ru::log::Warn(
                    "PhotoModeLutLoader: failed to decompress 128 KB LUT chunk for '%s' (got %zu bytes).",
                    kShippedLuts[static_cast<size_t>(i)].displayName, cubePixels.size());
                continue;
            }
            uint8_t* dst = g_lutSlab + static_cast<size_t>(i) * kLutByteSize;
            std::memcpy(dst, cubePixels.data(), kLutByteSize);
            g_lutPixels[i].store(dst, std::memory_order_release);
            ++loadedCount;
        }

        const ULONGLONG elapsedMs = GetTickCount64() - tStart;
        ru::log::Info(
            "PhotoModeLutLoader: loaded %d/%d native Redview County 32x32x32 RGBA8 3D LUTs in %llu ms.",
            loadedCount, kShippedLutCount, static_cast<unsigned long long>(elapsedMs));
        return loadedCount;
    } catch (const std::exception& e) {
        ru::log::Error("PhotoModeLutLoader: exception while loading shipped LUTs: %s.", e.what());
        return 0;
    } catch (...) {
        ru::log::Error("PhotoModeLutLoader: unknown exception while loading shipped LUTs.");
        return 0;
    }
}

} // namespace

int EnsureShippedLutsLoaded() noexcept {
    if (g_loadAttempted.load(std::memory_order_acquire)) {
        return g_loadedCount.load(std::memory_order_acquire);
    }

    AcquireSRWLockExclusive(&g_lutLoaderLock);
    int count = 0;
    if (!g_loadAttempted.load(std::memory_order_relaxed)) {
        count = LoadShippedLutsInternal();
        g_loadedCount.store(count, std::memory_order_release);
        g_loadAttempted.store(true, std::memory_order_release);
    } else {
        count = g_loadedCount.load(std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_lutLoaderLock);
    return count;
}

bool AreShippedLutsLoaded() noexcept {
    return g_loadAttempted.load(std::memory_order_acquire);
}

int GetLoadedShippedLutCount() noexcept {
    return g_loadedCount.load(std::memory_order_acquire);
}

const char* GetLutDisplayName(int lutIndex) noexcept {
    if (lutIndex <= 0 || lutIndex > kShippedLutCount) {
        return "None (Scene Default)";
    }
    return kShippedLuts[static_cast<size_t>(lutIndex - 1)].displayName;
}

const char* GetLutAssetPath(int lutIndex) noexcept {
    if (lutIndex <= 0 || lutIndex > kShippedLutCount) {
        return "";
    }
    return kShippedLuts[static_cast<size_t>(lutIndex - 1)].assetPath;
}

void* GetShippedLutSentinelTexture(int lutIndex) noexcept {
    if (lutIndex < 1 || lutIndex > kShippedLutCount) {
        return nullptr;
    }
    const int slot = lutIndex - 1;
    if (g_lutPixels[slot].load(std::memory_order_acquire) == nullptr) {
        return nullptr;
    }
    return static_cast<void*>(&g_sentinelKeys[slot]);
}

bool IsShippedLutSentinelTexture(const void* textureKey) noexcept {
    if (textureKey == nullptr) {
        return false;
    }
    const auto addr  = reinterpret_cast<uintptr_t>(textureKey);
    const auto begin = reinterpret_cast<uintptr_t>(&g_sentinelKeys[0]);
    const auto end   = reinterpret_cast<uintptr_t>(&g_sentinelKeys[kShippedLutCount]);
    if (addr < begin || addr >= end) {
        return false;
    }
    return ((addr - begin) % sizeof(SentinelLutKey)) == 0;
}

const uint8_t* LookupShippedLutPixels(const void* textureKey) noexcept {
    if (!IsShippedLutSentinelTexture(textureKey)) {
        return nullptr;
    }
    const auto* key = static_cast<const SentinelLutKey*>(textureKey);
    if (key->magic != kSentinelMagic || key->slotIndex >= static_cast<uint32_t>(kShippedLutCount)) {
        return nullptr;
    }
    return g_lutPixels[key->slotIndex].load(std::memory_order_acquire);
}

void ShutdownShippedLuts() noexcept {
    AcquireSRWLockExclusive(&g_lutLoaderLock);
    for (int i = 0; i < kShippedLutCount; ++i) {
        g_lutPixels[i].store(nullptr, std::memory_order_release);
    }
    g_loadedCount.store(0, std::memory_order_release);
    g_loadAttempted.store(false, std::memory_order_release);
    // Keep g_lutSlab allocated if ColorGradingUpdater's internal RB-tree [cgu+0x318] could still
    // hold cached pointers until process exit; releasing only if explicitly safe.
    ReleaseSRWLockExclusive(&g_lutLoaderLock);
}

} // namespace ru::photomode
