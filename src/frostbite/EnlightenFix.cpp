// SPDX-License-Identifier: MIT
#include "frostbite/EnlightenFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::frostbite {
namespace {

// Verified EnlightenDatabase::ctor in NFS14.exe v1.4.0.0 x64:
// - .pdata: 0x1406853B0..0x140685806
// - Stack TextureCreateDesc lives at [rbp - 0x39] (16-byte aligned):
//     +0x10 (rbp - 0x29): uint32_t width
//     +0x14 (rbp - 0x25): uint32_t height
//     +0x20 (rbp - 0x19): uint32_t mipCount (= 1)
//     +0x28 (rbp - 0x11): uint32_t format (0x0B RGBA8, 0x17 RG8, 0x0D R16)
//     +0x34 (rbp - 0x05): uint32_t bindFlags (= 8, D3D11_BIND_SHADER_RESOURCE)
//     +0x38 (rbp - 0x01): uint32_t initialDataCount (vanilla leaves 0)
//     +0x40 (rbp + 0x07): const D3D11_SUBRESOURCE_DATA* pInitialData (vanilla leaves NULL)
// - Dx11Texture::create (0x1405E8500) forwards desc+0x40 straight into
//   ID3D11Device::CreateTexture2D when desc+0x38 != 0 and never frees or
//   re-reads the pointer after CreateTexture2D returns (same pattern as
//   ColorAtlas @ 0x14064C340).
// - Vanilla EnlightenSystemInstance::init (0x14068A6A0) zeroes CPU chroma/luma
//   buffers (0x00) and fills direction (0xFF), but never uploads them before
//   newly streamed EnlightenDatabase sectors become renderable; shaders decode
//   uninitialized VRAM in t12/t13 as g = 1 - r - b, producing cyan/pink noise
//   on distant mountains for 1..N frames until the async Enlighten solver runs.
// - All three mid-hook sites have >= 51 bytes with zero interior branch targets
//   (clear through both 5B and 14B SafetyHook windows, strictly before call [rax+0x78]).
constexpr uintptr_t kAddrEnlightenDbCtorStart = 0x1406853B0ULL;
constexpr uintptr_t kAddrEnlightenDbCtorEnd   = 0x140685806ULL;
constexpr uintptr_t kAddrCreateEnvTexHook     = 0x140685493ULL; // fmt 0x0B RGBA8 (4 Bpp, 0xFF)
constexpr uintptr_t kAddrCreateChromaTexHook  = 0x1406854D8ULL; // fmt 0x17 RG8   (2 Bpp, 0x00)
constexpr uintptr_t kAddrCreateLumaTexHook    = 0x140685520ULL; // fmt 0x0D R16   (2 Bpp, 0x00)

constexpr uint32_t kMaxAtlasDim        = 4096u;
constexpr size_t   kCommitGranularity  = 64u * 1024u;
constexpr size_t   kMaxZeroAtlasBytes  = static_cast<size_t>(kMaxAtlasDim) * kMaxAtlasDim * 2u; // 32 MiB reserved
constexpr size_t   kMaxFfAtlasBytes    = static_cast<size_t>(kMaxAtlasDim) * kMaxAtlasDim * 4u; // 64 MiB reserved
constexpr uint32_t kSubresRingCount    = 64u;

struct SubresourceData {
    const void* pSysMem;
    uint32_t    sysMemPitch;
    uint32_t    sysMemSlicePitch;
};
static_assert(sizeof(SubresourceData) == 16u);
static_assert(std::is_trivially_copyable_v<SubresourceData>);

struct AtlasFillBuffer {
    uint8_t*            base          = nullptr;
    size_t              reservedBytes = 0u;
    std::atomic<size_t> committedBytes{0u};
    uint8_t             fillByte      = 0u;
};

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_createEnvTexHook{};
ru::NoDestruct<SafetyHookMid> g_createChromaTexHook{};
ru::NoDestruct<SafetyHookMid> g_createLumaTexHook{};
std::atomic<uint32_t>         g_activeEnlightenCalls{0u};
std::atomic<uint32_t>         g_initializedTexCount{0u};
std::atomic<bool>             g_warnedOversized{false};

SRWLOCK         g_atlasBufLock = SRWLOCK_INIT;
AtlasFillBuffer g_zeroAtlasBuf{nullptr, 0u, {0u}, 0x00u};
AtlasFillBuffer g_ffAtlasBuf{nullptr, 0u, {0u}, 0xFFu};

SubresourceData       g_subresRing[kSubresRingCount]{};
std::atomic<uint32_t> g_subresCursor{0u};

bool ReserveAtlasBuffer(AtlasFillBuffer& buf, size_t maxBytes, uint8_t fillByte) noexcept {
    void* mem = VirtualAlloc(nullptr, maxBytes, MEM_RESERVE, PAGE_READWRITE);
    if (!mem) {
        return false;
    }
    buf.base          = static_cast<uint8_t*>(mem);
    buf.reservedBytes = maxBytes;
    buf.fillByte      = fillByte;
    buf.committedBytes.store(0u, std::memory_order_release);
    return true;
}

void ReleaseAtlasBuffer(AtlasFillBuffer& buf) noexcept {
    AcquireSRWLockExclusive(&g_atlasBufLock);
    uint8_t* mem = buf.base;
    buf.base          = nullptr;
    buf.reservedBytes = 0u;
    buf.committedBytes.store(0u, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_atlasBufLock);
    if (mem) {
        VirtualFree(mem, 0, MEM_RELEASE);
    }
}

// Monotonically commits pages from a fixed MEM_RESERVE base so base never moves
// and already-committed bytes stay readable without locking during CreateTexture2D.
const void* EnsureAtlasFillData(AtlasFillBuffer& buf, size_t neededBytes) noexcept {
    if (neededBytes == 0u || neededBytes > buf.reservedBytes || !buf.base) {
        return nullptr;
    }
    if (buf.committedBytes.load(std::memory_order_acquire) >= neededBytes) {
        return buf.base;
    }

    AcquireSRWLockExclusive(&g_atlasBufLock);
    const size_t cur = buf.committedBytes.load(std::memory_order_relaxed);
    if (!buf.base || neededBytes > buf.reservedBytes) {
        ReleaseSRWLockExclusive(&g_atlasBufLock);
        return nullptr;
    }
    if (cur < neededBytes) {
        size_t target = (neededBytes + (kCommitGranularity - 1u)) & ~(kCommitGranularity - 1u);
        if (target > buf.reservedBytes) {
            target = buf.reservedBytes;
        }
        const size_t delta = target - cur;
        void* committed = VirtualAlloc(buf.base + cur, delta, MEM_COMMIT, PAGE_READWRITE);
        if (!committed) {
            ReleaseSRWLockExclusive(&g_atlasBufLock);
            return nullptr;
        }
        if (buf.fillByte != 0u) {
            std::memset(buf.base + cur, buf.fillByte, delta);
        }
        buf.committedBytes.store(target, std::memory_order_release);
    }
    const void* result = buf.base;
    ReleaseSRWLockExclusive(&g_atlasBufLock);
    return result;
}

void ClearInitialDataFields(uintptr_t rbp) noexcept {
    const uint32_t zeroCount = 0u;
    const uintptr_t nullPtr  = 0ULL;
    (void)ru::seh::WriteFieldSafeNoProtect(rbp - 0x01ULL, zeroCount);
    (void)ru::seh::WriteFieldSafeNoProtect(rbp + 0x07ULL, nullPtr);
}

void PatchEnlightenAtlasInitialData(SafetyHookContext& ctx, uint32_t bytesPerPixel, AtlasFillBuffer& fillBuf) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);

    const uintptr_t rbp = ctx.rbp;
    if (rbp < 0x39ULL || !ru::seh::IsPlausibleUserPtr(rbp - 0x39ULL)) {
        return;
    }

    uint32_t width  = 0u;
    uint32_t height = 0u;
    if (!ru::seh::SafeReadU32(rbp - 0x29ULL, width) ||
        !ru::seh::SafeReadU32(rbp - 0x25ULL, height)) {
        ClearInitialDataFields(rbp);
        return;
    }

    if (width == 0u || height == 0u || width > kMaxAtlasDim || height > kMaxAtlasDim) {
        ClearInitialDataFields(rbp);
        if (!g_warnedOversized.exchange(true, std::memory_order_relaxed)) {
            log::Warn("EnlightenFix: skipped initial data for out-of-range atlas (%ux%u, bpp=%u).",
                      width, height, bytesPerPixel);
        }
        return;
    }

    const size_t rowPitch   = static_cast<size_t>(width) * static_cast<size_t>(bytesPerPixel);
    const size_t totalBytes = rowPitch * static_cast<size_t>(height);
    const void* sysMem      = EnsureAtlasFillData(fillBuf, totalBytes);
    if (!sysMem) {
        ClearInitialDataFields(rbp);
        return;
    }

    const uint32_t slotIdx = g_subresCursor.fetch_add(1u, std::memory_order_relaxed) & (kSubresRingCount - 1u);
    SubresourceData& slot  = g_subresRing[slotIdx];
    slot.pSysMem           = sysMem;
    slot.sysMemPitch       = static_cast<uint32_t>(rowPitch);
    slot.sysMemSlicePitch  = 0u;

    const uint32_t initCount = 1u;
    const uintptr_t dataPtr  = reinterpret_cast<uintptr_t>(&slot);
    if (!ru::seh::WriteFieldSafeNoProtect(rbp - 0x01ULL, initCount) ||
        !ru::seh::WriteFieldSafeNoProtect(rbp + 0x07ULL, dataPtr)) {
        ClearInitialDataFields(rbp);
        return;
    }

    const uint32_t count = g_initializedTexCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (count == 1u) {
        log::Info("EnlightenFix: initialized first streaming EnlightenDatabase GPU atlas (%ux%u, bpp=%u, fill=0x%02X).",
                  width, height, bytesPerPixel, static_cast<unsigned>(fillBuf.fillByte));
    }
}

void OnEnlightenCreateEnvTex(SafetyHookContext& ctx) {
    PatchEnlightenAtlasInitialData(ctx, 4u, g_ffAtlasBuf);
}

void OnEnlightenCreateChromaTex(SafetyHookContext& ctx) {
    PatchEnlightenAtlasInitialData(ctx, 2u, g_zeroAtlasBuf);
}

void OnEnlightenCreateLumaTex(SafetyHookContext& ctx) {
    PatchEnlightenAtlasInitialData(ctx, 2u, g_zeroAtlasBuf);
}

} // namespace

void InstallEnlightenHooks() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    if (!ReserveAtlasBuffer(g_zeroAtlasBuf, kMaxZeroAtlasBytes, 0x00u) ||
        !ReserveAtlasBuffer(g_ffAtlasBuf, kMaxFfAtlasBytes, 0xFFu)) {
        ReleaseAtlasBuffer(g_ffAtlasBuf);
        ReleaseAtlasBuffer(g_zeroAtlasBuf);
        log::Warn("EnlightenFix: VirtualAlloc MEM_RESERVE failed; hooks not installed.");
        return;
    }

    static constexpr uint8_t kExpectedEnvBytes[14] = {
        0xC7, 0x45, 0xEF, 0x0B, 0x00, 0x00, 0x00,
        0x48, 0x8B, 0x0D, 0xF7, 0x1F, 0x6B, 0x01,
    };
    static constexpr uint8_t kExpectedChromaBytes[14] = {
        0xC7, 0x45, 0xEF, 0x17, 0x00, 0x00, 0x00,
        0x48, 0x8B, 0x0D, 0xB2, 0x1F, 0x6B, 0x01,
    };
    static constexpr uint8_t kExpectedLumaBytes[14] = {
        0xC7, 0x45, 0xEF, 0x0D, 0x00, 0x00, 0x00,
        0x48, 0x8B, 0x0D, 0x6A, 0x1F, 0x6B, 0x01,
    };

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeEnlightenCalls, 200);

    const bool okPdata = ru::hooks::VerifyFunctionPdata(
        kAddrEnlightenDbCtorStart,
        kAddrEnlightenDbCtorEnd,
        "EnlightenDatabase::ctor",
        true);

    const bool okEnv = okPdata && tx.AddMidVerified(
        g_createEnvTexHook,
        kAddrCreateEnvTexHook,
        kExpectedEnvBytes,
        sizeof(kExpectedEnvBytes),
        &OnEnlightenCreateEnvTex,
        "EnlightenFix::EnvTex");

    const bool okChroma = okEnv && tx.AddMidVerified(
        g_createChromaTexHook,
        kAddrCreateChromaTexHook,
        kExpectedChromaBytes,
        sizeof(kExpectedChromaBytes),
        &OnEnlightenCreateChromaTex,
        "EnlightenFix::ChromaTex");

    const bool okLuma = okChroma && tx.AddMidVerified(
        g_createLumaTexHook,
        kAddrCreateLumaTexHook,
        kExpectedLumaBytes,
        sizeof(kExpectedLumaBytes),
        &OnEnlightenCreateLumaTex,
        "EnlightenFix::LumaTex");

    if (okLuma) {
        tx.Commit();
        log::Info("EnlightenFix: hooks armed in EnlightenDatabase::ctor (Env=0x%llX, Chroma=0x%llX, Luma=0x%llX).",
                  static_cast<unsigned long long>(kAddrCreateEnvTexHook),
                  static_cast<unsigned long long>(kAddrCreateChromaTexHook),
                  static_cast<unsigned long long>(kAddrCreateLumaTexHook));
    } else {
        tx.Rollback();
        if (g_initializedTexCount.load(std::memory_order_acquire) == 0u) {
            ReleaseAtlasBuffer(g_ffAtlasBuf);
            ReleaseAtlasBuffer(g_zeroAtlasBuf);
        }
        log::Warn("EnlightenFix: verification or mid-hook install failed; rolled back.");
    }
}

void ShutdownEnlightenHooks() {
    if (*g_createLumaTexHook) {
        g_createLumaTexHook->disable();
    }
    if (*g_createChromaTexHook) {
        g_createChromaTexHook->disable();
    }
    if (*g_createEnvTexHook) {
        g_createEnvTexHook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeEnlightenCalls, 200)) {
        g_createLumaTexHook->reset();
        g_createChromaTexHook->reset();
        g_createEnvTexHook->reset();
        // Retain atlas buffers once any hook has supplied a pointer to CreateTexture2D
        // (CreateTexture2D runs immediately after the mid-hook returns, outside g_activeEnlightenCalls).
        if (g_initializedTexCount.load(std::memory_order_acquire) == 0u) {
            ReleaseAtlasBuffer(g_ffAtlasBuf);
            ReleaseAtlasBuffer(g_zeroAtlasBuf);
        }
    } else {
        log::Warn("EnlightenFix: shutdown drain timed out; retaining disabled mid-hook stubs and atlas buffers.");
    }
}

} // namespace ru::frostbite
