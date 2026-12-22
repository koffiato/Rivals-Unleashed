// SPDX-License-Identifier: MIT
#include "profiler/SymbolResolver.h"

#include "core/Logger.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace ru::profiler {
namespace {

struct SymbolEntry {
    uint32_t rva        = 0;
    uint32_t size       = 0;
    uint32_t nameOffset = 0;
};

std::atomic<bool>        g_initialized{false};
std::atomic<size_t>      g_loadedSymbols{0};
SRWLOCK                  g_symLock = SRWLOCK_INIT;
std::vector<SymbolEntry> g_symbols{};
std::string              g_namePool{};

void LoadSymbolFile(const std::filesystem::path& path) noexcept {
    LARGE_INTEGER freq{};
    LARGE_INTEGER t0{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        return;
    }
    const std::streamoff fileSize = in.tellg();
    if (fileSize <= 0) {
        return;
    }
    std::string raw;
    try {
        raw.resize(static_cast<size_t>(fileSize));
    } catch (...) {
        ru::log::Warn("Profiler: out of memory reading %s.", path.filename().string().c_str());
        return;
    }
    in.seekg(0, std::ios::beg);
    if (!in.read(raw.data(), fileSize)) {
        ru::log::Warn("Profiler: failed reading %s.", path.filename().string().c_str());
        return;
    }

    g_symbols.clear();
    g_namePool.clear();
    try {
        g_symbols.reserve(200000u);
        g_namePool.reserve(8u * 1024u * 1024u);
    } catch (...) {
        // Proceed without pre-reservation if memory is tight.
    }

    const char* cur = raw.data();
    const char* end = cur + raw.size();
    while (cur < end) {
        const char* nl = static_cast<const char*>(std::memchr(cur, '\n', static_cast<size_t>(end - cur)));
        const char* lineEnd = nl ? nl : end;
        const char* p = cur;
        cur = nl ? (nl + 1) : end;

        while (p < lineEnd && (*p == ' ' || *p == '\t' || *p == '\r')) {
            ++p;
        }
        if (p >= lineEnd || *p == '#') {
            continue;
        }

        char* end1 = nullptr;
        const unsigned long long rva = std::strtoull(p, &end1, 16);
        if (end1 == p || end1 >= lineEnd || rva > 0xFFFFFFFFULL) {
            continue;
        }
        char* end2 = nullptr;
        const unsigned long long size = std::strtoull(end1, &end2, 16);
        if (end2 == end1 || end2 >= lineEnd || size > 0xFFFFFFFFULL) {
            continue;
        }

        const char* nameStart = end2;
        while (nameStart < lineEnd && (*nameStart == ' ' || *nameStart == '\t')) {
            ++nameStart;
        }
        const char* nameEnd = lineEnd;
        while (nameEnd > nameStart && (nameEnd[-1] == '\r' || nameEnd[-1] == ' ' || nameEnd[-1] == '\t')) {
            --nameEnd;
        }
        if (nameEnd <= nameStart) {
            continue;
        }

        const size_t nameOffset = g_namePool.size();
        if (nameOffset > 0xFFFFFFFFULL) {
            break;
        }
        try {
            g_namePool.append(nameStart, static_cast<size_t>(nameEnd - nameStart));
            g_namePool.push_back('\0');
            g_symbols.push_back(SymbolEntry{
                static_cast<uint32_t>(rva),
                static_cast<uint32_t>(size),
                static_cast<uint32_t>(nameOffset),
            });
        } catch (...) {
            break;
        }
    }

    std::sort(g_symbols.begin(), g_symbols.end(), [](const SymbolEntry& a, const SymbolEntry& b) {
        return a.rva < b.rva;
    });

    g_loadedSymbols.store(g_symbols.size(), std::memory_order_release);

    LARGE_INTEGER t1{};
    QueryPerformanceCounter(&t1);
    const double loadMs = (freq.QuadPart > 0)
                              ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
                              : 0.0;
    ru::log::Info("Profiler: loaded %zu external symbols from %s in %.1f ms.",
                  g_symbols.size(),
                  path.filename().string().c_str(),
                  loadMs);
}

} // namespace

void InitializeSymbols(const std::filesystem::path& moduleDir) noexcept {
    if (g_initialized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    AcquireSRWLockExclusive(&g_symLock);
    if (GetModuleHandleW(nullptr) != nullptr) {
        const std::filesystem::path symPath = moduleDir / L"NFS14_symbols.txt";
        if (std::filesystem::exists(symPath)) {
            LoadSymbolFile(symPath);
        } else {
            ru::log::Info("Profiler: no sibling NFS14_symbols.txt found.");
        }
    }
    ReleaseSRWLockExclusive(&g_symLock);
}

size_t GetLoadedExternalSymbolCount() noexcept {
    return g_loadedSymbols.load(std::memory_order_acquire);
}

} // namespace ru::profiler
