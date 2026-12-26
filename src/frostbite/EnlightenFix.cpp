// SPDX-License-Identifier: MIT
#include "frostbite/EnlightenFix.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Singletons.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <d3d11.h>
#include <intrin.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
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

// Verified EnlightenPointLightVisibility addresses:
// - CopyResource callsite (.pdata 0x14068E060..0x14068E396):
//     0x14068E31B: 4C 8B C0  mov r8, rax       (srcGpuTex: Dx11Texture*)
//     0x14068E31E: 48 8B D3  mov rdx, rbx      (stockStagingTex: Dx11Texture*)
//     0x14068E321: 49 8B CF  mov rcx, r15      (Dx11RenderContext*)
//     0x14068E324: FF 57 60  call [rdi + 0x60] (copyTexture)
//     0x14068E327: 41 FF C4  inc r12d          (skip target)
// - getOrUpdateGpuVisibility (.pdata 0x140690350..0x140690419):
//     Blocks Dx11Render on Dx11RenderDevice::lock(MAP_READ, 0) every frame per visible spotlight.
// - EnlightenPointLightVisibility::~dtor (.pdata 0x140687020..0x140687102):
//     Releases per-manager 4-slot staging rings cleanly with zero COM leaks.
constexpr uintptr_t kAddrVisCopyFuncBegin     = 0x14068E060ULL;
constexpr uintptr_t kAddrVisCopyFuncEnd       = 0x14068E396ULL;
constexpr uintptr_t kAddrVisCopyMidSite       = 0x14068E31BULL;
constexpr uintptr_t kAddrVisCopySkipTarget    = 0x14068E327ULL;

constexpr uintptr_t kAddrVisGetOrUpdateBegin  = 0x140690350ULL;
constexpr uintptr_t kAddrVisGetOrUpdateEnd    = 0x140690419ULL;

constexpr uintptr_t kAddrVisDtorBegin         = 0x140687020ULL;
constexpr uintptr_t kAddrVisDtorEnd           = 0x140687102ULL;

// Verified EnlightenRuntime::update non-blocking radiosity wait:
// - EnlightenRuntime::update (.pdata 0x14068E3A0..0x14068EF04):
//     0x14068E425: Mutex::lock(rbx = this + 0xD70)
//     0x14068E432: isJobHandleValid(r14 = this + 0x20) -> je 0x14068E44F
//     0x14068E43E: isJobFinished(r14)                  -> jne 0x14068E44F
//     0x14068E447: 49 8B CE        mov rcx, r14
//     0x14068E44A: E8 B1 60 AA FF  call JobManager::waitForJob (0x140134500)
//     0x14068EECD: 48 85 DB 74 08 48 8B CB E8 B6 59 AD FF  test rbx,rbx; je epilogue; Mutex::unlock(rbx)
// - EnlightenRuntime::~EnlightenRuntime (.pdata 0x1406871A0..0x1406874AF):
//     Frees [this+0x3F8..0x470] and [this+0x180] without joining jobHandle (+0x20).
//     We guard ~dtor with JobManager::waitForJob(this+0x20) so deferring update
//     can never leave an in-flight radiosity job alive across runtime destruction.
constexpr uintptr_t kAddrEnlightenUpdateBegin = 0x14068E3A0ULL;
constexpr uintptr_t kAddrEnlightenUpdateEnd   = 0x14068EF04ULL;
constexpr uintptr_t kAddrRadiosityWaitSite    = 0x14068E447ULL;
constexpr uintptr_t kAddrRadiosityUnlockExit  = 0x14068EECDULL;

constexpr uintptr_t kAddrEnlightenDtorBegin   = 0x1406871A0ULL;
constexpr uintptr_t kAddrEnlightenDtorEnd     = 0x1406874AFULL;

// EnlightenRuntime::removeDatabase (0x140690FE0, chunk1 .pdata 0x140690FF8..0x1406910A8):
//   0x14069100D: call Mutex::lock(rbx = this + 0xD70)
//   0x140691012: 48 8B 87 08 01 00 00  mov rax, [rdi + 0x108]
//   0x140691019: 33 ED                 xor ebp, ebp
// Called from EnlightenDatabase::~dtor (0x1406908B7) on sublevel unload without joining
// jobHandle (+0x20). Waiting at 0x140691012 (after m_mutex is locked, matching
// EnlightenRuntime::update's exact lock order) prevents any deferred radiosity job from
// reading freed EnlightenDatabase arrays.
constexpr uintptr_t kAddrEnlightenRemoveDbChunkBeg = 0x140690FF8ULL;
constexpr uintptr_t kAddrEnlightenRemoveDbChunkEnd = 0x1406910A8ULL;
constexpr uintptr_t kAddrEnlightenRemoveDbWaitMid  = 0x140691012ULL;

constexpr uintptr_t kAddrJobManagerWaitForJob    = 0x140134500ULL;
constexpr uintptr_t kAddrJobManagerWaitForJobEnd = 0x140134531ULL;

constexpr uintptr_t kOffEnlightenJobHandle      = 0x0020ULL;
constexpr uintptr_t kOffEnlightenMutex          = 0x0D70ULL;
constexpr uint32_t  kMinDefersPerRadiosityJob   = 3u;
constexpr uint32_t  kMaxDefersPerRadiosityJobCap = 16u;
constexpr float     kTargetMaxRadiosityDeferSec = 0.10f;

using FnJobManagerWaitForJob = void(__fastcall*)(void* jobHandle);

// DetectCpuSimdFlags (.pdata 0x140D2DF80..0x140D2E073): runs 3 uncached cpuid instructions
// per SolveIrradianceDirectionalCompressed call and omits _xgetbv(0) OSXSAVE/AVX validation.
constexpr uintptr_t kAddrDetectCpuSimdStart    = 0x140D2DF80ULL;
constexpr uintptr_t kAddrDetectCpuSimdEnd      = 0x140D2E073ULL;

constexpr uint8_t kSigDetectCpuSimdProlog[16] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
    0x05, 0xF3, 0xB1, 0xCE, 0x00, 0x48, 0x33, 0xC4,
};

// Verified EnlightenRuntime::addDynamicEnlightenEntity / syncRadiosityModifiers sites:
// - addDynamicEnlightenEntity chunk 0 (.pdata 0x140688BE0..0x140688C22)
// - addDynamicEnlightenEntity chunk 4 (.pdata 0x140688E21..0x140688E2D):
//     0x140688E21: C6 40 28 01  mov byte ptr [rax+0x28], 1 (sets global shaderDb dirty)
// - syncRadiosityModifiers chunk 0 (.pdata 0x140696840..0x14069686B)
constexpr uintptr_t kAddrAddDynEnlightenBegin        = 0x140688BE0ULL;
constexpr uintptr_t kAddrAddDynEnlightenEnd          = 0x140688C22ULL;
constexpr uintptr_t kAddrAddDynEnlightenDirtySite    = 0x140688E21ULL;
constexpr uintptr_t kAddrAddDynEnlightenDirtyEnd     = 0x140688E2DULL;
constexpr uintptr_t kAddrSyncRadiosityBegin          = 0x140696840ULL;
constexpr uintptr_t kAddrSyncRadiosityEnd            = 0x14069686BULL;

constexpr uintptr_t kAddrEndClusterAlbedoWorkspace   = 0x140D20400ULL;
constexpr uintptr_t kAddrEndClusterAlbedoWsEnd       = 0x140D2049EULL;
constexpr uintptr_t kAddrGeoGuidInvalidLo            = 0x141A1A2B8ULL;
constexpr uintptr_t kAddrGeoGuidInvalidHi            = 0x141A1A2C0ULL;

constexpr uintptr_t kOffEnlightenShaderDb            = 0x03C0ULL;
constexpr uintptr_t kOffEnlightenSettings            = 0x03C8ULL;
constexpr uintptr_t kOffEnlightenSkyColor            = 0x03E0ULL;
constexpr uintptr_t kOffEnlightenDynEntitiesBeg      = 0x04A0ULL;
constexpr uintptr_t kOffEnlightenDynEntitiesEnd      = 0x04A8ULL;
constexpr uintptr_t kOffEnlightenModifiersBeg        = 0x0540ULL;
constexpr uintptr_t kOffEnlightenModifiersEnd        = 0x0548ULL;
constexpr uintptr_t kStrideEnlightenModifier         = 0x0030ULL;
constexpr uintptr_t kStrideEnlightenSystemInst       = 0x1B90ULL;
constexpr uint64_t  kEnlightenSkyMaterialId          = 0x3039ULL;
constexpr size_t    kMaxDirtyEnlightenEntries        = 512u;
constexpr size_t    kMaxChangedEnlightenMatIds       = 32u;

using FnEndClusterAlbedoWorkspace = void(__fastcall*)(void* clusterAlbedoWs, void* inputWs);

constexpr uintptr_t kGlobalDx11RenderDevice   = ru::frostbite::kGlobalDx11RenderDevice;
constexpr uintptr_t kOffDx11DeviceImmCtx      = 0x00F8ULL; // ID3D11DeviceContext* (verified @ 0x1405EA232)
constexpr uintptr_t kOffDx11CtxD3dContext     = 0x0018ULL; // ID3D11DeviceContext* (verified @ 0x1405F64B9)
constexpr uintptr_t kOffDx11TexD3dResource    = 0x0098ULL; // ID3D11Texture2D*

constexpr uint32_t kVisRingDepth              = 4u;
constexpr uint32_t kMaxVisRingEntries         = 16u; // At most 4 slots per manager

using FnDeviceOwnershipOp = void(__fastcall*)(void*);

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
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookMid>    g_createEnvTexHook{};
ru::NoDestruct<SafetyHookMid>    g_createChromaTexHook{};
ru::NoDestruct<SafetyHookMid>    g_createLumaTexHook{};
ru::NoDestruct<SafetyHookMid>    g_visCopyMidHook{};
ru::NoDestruct<SafetyHookInline> g_visGetOrUpdateHook{};
ru::NoDestruct<SafetyHookInline> g_visDtorHook{};
ru::NoDestruct<SafetyHookMid>    g_radiosityWaitMidHook{};
ru::NoDestruct<SafetyHookMid>    g_enlightenRemoveDbMidHook{};
ru::NoDestruct<SafetyHookInline> g_enlightenDtorHook{};
ru::NoDestruct<SafetyHookInline> g_detectCpuSimdHook{};
ru::NoDestruct<SafetyHookInline> g_addDynEnlightenHook{};
ru::NoDestruct<SafetyHookInline> g_syncRadiosityHook{};
std::atomic<uint32_t>            g_cachedCpuSimdFlags{0xFFFFFFFFu};

struct DirtyEnlightenEntry {
    uintptr_t runtime = 0ULL;
    uintptr_t entity  = 0ULL;
};
SRWLOCK                                                g_dirtyEnlightenLock = SRWLOCK_INIT;
std::array<DirtyEnlightenEntry, kMaxDirtyEnlightenEntries> g_dirtyEnlightenEntries{};
size_t                                                 g_dirtyEnlightenCount = 0u;
bool                                                   g_dirtyEnlightenOverflow = false;
std::atomic<uint32_t>            g_activeEnlightenCalls{0u};
std::atomic<uint32_t>            g_initializedTexCount{0u};
std::atomic<bool>                g_warnedOversized{false};
std::atomic<bool>                g_waitForJobVerified{false};

// Render-thread-only state (EnlightenRuntime::update runs exclusively on Dx11Render under m_ownershipMutex).
struct RadiosityDeferState {
    uintptr_t runtimePtr = 0u;
    uint64_t  handle0    = 0u;
    uint64_t  handle1    = 0u;
    uint64_t  handle2    = 0u;
    uint32_t  deferCount = 0u;
};
RadiosityDeferState g_radiosityDeferState{};

struct VisStagingRingEntry {
    uintptr_t                                       visMgr = 0;
    uintptr_t                                       stockStagingTex = 0;
    std::array<ID3D11Texture2D*, kVisRingDepth>     ring{};
    UINT                                            width = 0;
    UINT                                            height = 0;
    DXGI_FORMAT                                     format = DXGI_FORMAT_UNKNOWN;
    uint64_t                                        writeSeq = 0;
    uint64_t                                        readSeq = 0;
    bool                                            inUse = false;
};

SRWLOCK                                                g_visRingLock = SRWLOCK_INIT;
std::array<VisStagingRingEntry, kMaxVisRingEntries>    g_visRingEntries{};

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

void ReleaseVisRingTextures(std::array<ID3D11Texture2D*, kVisRingDepth>& ring) noexcept {
    for (auto*& tex : ring) {
        ru::mem::SafeRelease(tex);
    }
}

void ReleaseAllVisRingsForManager(uintptr_t visMgr, bool releaseAll) noexcept {
    std::array<ID3D11Texture2D*, kMaxVisRingEntries * kVisRingDepth> toRelease{};
    size_t releaseCount = 0u;

    AcquireSRWLockExclusive(&g_visRingLock);
    for (auto& entry : g_visRingEntries) {
        if (!entry.inUse) {
            continue;
        }
        if (releaseAll || entry.visMgr == visMgr) {
            for (auto*& tex : entry.ring) {
                if (tex != nullptr && releaseCount < toRelease.size()) {
                    toRelease[releaseCount++] = tex;
                    tex = nullptr;
                }
            }
            entry.visMgr          = 0;
            entry.stockStagingTex = 0;
            entry.width           = 0;
            entry.height          = 0;
            entry.format          = DXGI_FORMAT_UNKNOWN;
            entry.writeSeq        = 0;
            entry.readSeq         = 0;
            entry.inUse           = false;
        }
    }
    ReleaseSRWLockExclusive(&g_visRingLock);

    for (size_t i = 0u; i < releaseCount; ++i) {
        toRelease[i]->Release();
    }
}

bool EnsureVisRingAllocated(
    VisStagingRingEntry& entry,
    ID3D11DeviceContext* d3dCtx,
    const D3D11_TEXTURE2D_DESC& srcDesc) noexcept {
    if (entry.ring[0] != nullptr &&
        entry.width == srcDesc.Width &&
        entry.height == srcDesc.Height &&
        entry.format == srcDesc.Format) {
        return true;
    }

    ReleaseVisRingTextures(entry.ring);
    entry.writeSeq = 0;
    entry.readSeq  = 0;
    entry.width    = 0;
    entry.height   = 0;
    entry.format   = DXGI_FORMAT_UNKNOWN;

    ID3D11Device* dev = nullptr;
    d3dCtx->GetDevice(&dev);
    if (!dev) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width              = srcDesc.Width;
    desc.Height             = srcDesc.Height;
    desc.MipLevels          = 1u;
    desc.ArraySize          = 1u;
    desc.Format             = srcDesc.Format;
    desc.SampleDesc.Count   = 1u;
    desc.SampleDesc.Quality = 0u;
    desc.Usage              = D3D11_USAGE_STAGING;
    desc.BindFlags          = 0u;
    desc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags          = 0u;

    bool allOk = true;
    for (uint32_t i = 0u; i < kVisRingDepth; ++i) {
        if (FAILED(dev->CreateTexture2D(&desc, nullptr, &entry.ring[i])) || entry.ring[i] == nullptr) {
            allOk = false;
            break;
        }
    }
    dev->Release();

    if (!allOk) {
        ReleaseVisRingTextures(entry.ring);
        return false;
    }

    entry.width  = srcDesc.Width;
    entry.height = srcDesc.Height;
    entry.format = srcDesc.Format;
    return true;
}

void OnVisCopyMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);

    const uintptr_t visMgr          = ctx.r14;
    const uintptr_t renderCtx       = ctx.r15;
    const uintptr_t srcDx11Tex      = ctx.rax;
    const uintptr_t stockStagingTex = ctx.rbx;
    if (!ru::seh::IsPlausibleUserPtr(visMgr) ||
        !ru::seh::IsPlausibleUserPtr(renderCtx) ||
        !ru::seh::IsPlausibleUserPtr(srcDx11Tex) ||
        !ru::seh::IsPlausibleUserPtr(stockStagingTex)) {
        return;
    }

    uintptr_t d3dCtxPtr = 0;
    uintptr_t srcTexPtr = 0;
    if (!ru::seh::SafeReadPtr(renderCtx + kOffDx11CtxD3dContext, d3dCtxPtr) ||
        !ru::seh::SafeReadPtr(srcDx11Tex + kOffDx11TexD3dResource, srcTexPtr) ||
        !ru::seh::IsPlausibleUserPtr(d3dCtxPtr) ||
        !ru::seh::IsPlausibleUserPtr(srcTexPtr)) {
        return;
    }

    auto* d3dCtx    = reinterpret_cast<ID3D11DeviceContext*>(d3dCtxPtr);
    auto* srcD3dTex = reinterpret_cast<ID3D11Texture2D*>(srcTexPtr);

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcD3dTex->GetDesc(&srcDesc);
    if (srcDesc.Width == 0u || srcDesc.Height == 0u || srcDesc.Format != DXGI_FORMAT_R8_UNORM) {
        return;
    }

    // Lock ordering: Dx11RenderDevice::m_ownershipMutex (already held on Dx11Render) -> g_visRingLock.
    AcquireSRWLockExclusive(&g_visRingLock);
    VisStagingRingEntry* target = nullptr;
    VisStagingRingEntry* freeSlot = nullptr;
    for (auto& entry : g_visRingEntries) {
        if (entry.inUse && entry.visMgr == visMgr && entry.stockStagingTex == stockStagingTex) {
            target = &entry;
            break;
        }
        if (!entry.inUse && !freeSlot) {
            freeSlot = &entry;
        }
    }
    if (!target && freeSlot) {
        target                  = freeSlot;
        target->visMgr          = visMgr;
        target->stockStagingTex = stockStagingTex;
        target->inUse           = true;
        target->writeSeq        = 0;
        target->readSeq         = 0;
    }

    bool copied = false;
    if (target && EnsureVisRingAllocated(*target, d3dCtx, srcDesc)) {
        if (target->writeSeq >= target->readSeq + kVisRingDepth) {
            target->readSeq = target->writeSeq - (kVisRingDepth - 1u);
        }
        ID3D11Texture2D* dstStaging = target->ring[static_cast<size_t>(target->writeSeq & (kVisRingDepth - 1u))];
        if (dstStaging) {
            d3dCtx->CopyResource(dstStaging, srcD3dTex);
            ++target->writeSeq;
            copied = true;
        }
    }
    ReleaseSRWLockExclusive(&g_visRingLock);

    if (copied) {
        ctx.rip = kAddrVisCopySkipTarget;
    }
}

void* __fastcall Hooked_GetOrUpdateGpuVisibility(void* visMgrPtr, uint16_t lightId) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);
    if (!*g_visGetOrUpdateHook) {
        return nullptr;
    }
    const uintptr_t visMgr = reinterpret_cast<uintptr_t>(visMgrPtr);
    if (!ru::seh::IsPlausibleUserPtr(visMgr)) {
        return g_visGetOrUpdateHook->call<void*>(visMgrPtr, lightId);
    }

    uintptr_t slotsBeg = 0;
    uintptr_t slotsEnd = 0;
    uint32_t  mirrorBytes = 0;
    if (!ru::seh::SafeReadPtr(visMgr + 0x38ULL, slotsBeg) ||
        !ru::seh::SafeReadPtr(visMgr + 0x40ULL, slotsEnd) ||
        !ru::seh::SafeReadU32(visMgr + 0x08ULL, mirrorBytes) ||
        slotsEnd < slotsBeg) {
        return g_visGetOrUpdateHook->call<void*>(visMgrPtr, lightId);
    }

    const size_t slotCount = static_cast<size_t>((slotsEnd - slotsBeg) >> 5u);
    if (slotCount == 0u || !ru::seh::IsPlausibleUserPtr(slotsBeg)) {
        return nullptr;
    }
    if (slotCount > 64u) {
        return g_visGetOrUpdateHook->call<void*>(visMgrPtr, lightId);
    }

    uintptr_t matchedSlot = 0;
    for (size_t i = 0u; i < slotCount; ++i) {
        const uintptr_t slotAddr = slotsBeg + (i << 5u);
        uint32_t idWord = 0;
        if (ru::seh::SafeReadU32(slotAddr + 0x18ULL, idWord) &&
            static_cast<uint16_t>(idWord & 0xFFFFu) == lightId) {
            matchedSlot = slotAddr;
            break;
        }
    }
    if (!matchedSlot) {
        return nullptr;
    }

    uintptr_t stockStagingTex = 0;
    uintptr_t cpuMirrorAddr   = 0;
    if (!ru::seh::SafeReadPtr(matchedSlot + 0x08ULL, stockStagingTex) ||
        !ru::seh::SafeReadPtr(matchedSlot + 0x10ULL, cpuMirrorAddr) ||
        !ru::seh::IsPlausibleUserPtr(cpuMirrorAddr)) {
        return g_visGetOrUpdateHook->call<void*>(visMgrPtr, lightId);
    }

    uintptr_t dx11Dev = 0;
    uintptr_t dx11DevVtbl = 0;
    uintptr_t lockFnAddr = 0;
    uintptr_t unlockFnAddr = 0;
    uintptr_t immCtxAddr = 0;
    if (!ru::seh::SafeReadPtr(kGlobalDx11RenderDevice, dx11Dev) ||
        !ru::seh::IsPlausibleUserPtr(dx11Dev) ||
        !ru::seh::SafeReadPtr(dx11Dev, dx11DevVtbl) ||
        !ru::seh::SafeReadPtr(dx11DevVtbl + 0x30ULL, lockFnAddr) ||
        !ru::seh::SafeReadPtr(dx11DevVtbl + 0x38ULL, unlockFnAddr) ||
        !ru::seh::SafeReadPtr(dx11Dev + kOffDx11DeviceImmCtx, immCtxAddr) ||
        !ru::seh::IsPlausibleUserPtr(immCtxAddr)) {
        return g_visGetOrUpdateHook->call<void*>(visMgrPtr, lightId);
    }

    auto* const d3dCtx = reinterpret_cast<ID3D11DeviceContext*>(immCtxAddr);
    auto* const devObj = reinterpret_cast<void*>(dx11Dev);
    const auto acquireOwnership = reinterpret_cast<FnDeviceOwnershipOp>(lockFnAddr);
    const auto releaseOwnership = reinterpret_cast<FnDeviceOwnershipOp>(unlockFnAddr);

    // Lock ordering matches OnVisCopyMid: Dx11RenderDevice::m_ownershipMutex -> g_visRingLock.
    acquireOwnership(devObj);
    AcquireSRWLockExclusive(&g_visRingLock);

    bool handledByRing = false;
    for (auto& entry : g_visRingEntries) {
        if (!entry.inUse || entry.visMgr != visMgr || entry.stockStagingTex != stockStagingTex) {
            continue;
        }
        handledByRing = true;
        if (entry.writeSeq > entry.readSeq && entry.width > 0u && entry.height > 0u && mirrorBytes > 0u) {
            // Probe newest-first with D3D11_MAP_FLAG_DO_NOT_WAIT so we copy the freshest
            // completed GPU snapshot with zero pipeline stall, or keep the prior cpuMirror.
            const uint64_t newest = entry.writeSeq - 1u;
            const uint64_t oldest = (entry.writeSeq > kVisRingDepth)
                                        ? std::max(entry.readSeq, entry.writeSeq - kVisRingDepth)
                                        : entry.readSeq;
            for (uint64_t seq = newest;; --seq) {
                ID3D11Texture2D* tex = entry.ring[static_cast<size_t>(seq & (kVisRingDepth - 1u))];
                if (tex != nullptr) {
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    const HRESULT hr = d3dCtx->Map(
                        tex,
                        0u,
                        D3D11_MAP_READ,
                        D3D11_MAP_FLAG_DO_NOT_WAIT,
                        &mapped);
                    if (SUCCEEDED(hr)) {
                        if (mapped.pData != nullptr) {
                            auto* dst = reinterpret_cast<uint8_t*>(cpuMirrorAddr);
                            const auto* src = static_cast<const uint8_t*>(mapped.pData);
                            const UINT rowBytes = entry.width;
                            const UINT maxRows = std::min<UINT>(entry.height, mirrorBytes / rowBytes);
                            for (UINT y = 0u; y < maxRows; ++y) {
                                std::memcpy(dst + static_cast<size_t>(y) * rowBytes,
                                            src + static_cast<size_t>(y) * mapped.RowPitch,
                                            rowBytes);
                            }
                            entry.readSeq = seq + 1u;
                        }
                        d3dCtx->Unmap(tex, 0u);
                        if (mapped.pData != nullptr) {
                            break;
                        }
                    }
                }
                if (seq == oldest) {
                    break;
                }
            }
        }
        break;
    }

    ReleaseSRWLockExclusive(&g_visRingLock);
    releaseOwnership(devObj);

    if (handledByRing) {
        return reinterpret_cast<void*>(cpuMirrorAddr);
    }
    return g_visGetOrUpdateHook->call<void*>(visMgrPtr, lightId);
}

void __fastcall Hooked_VisManagerDtor(void* visMgrPtr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);
    if (visMgrPtr) {
        ReleaseAllVisRingsForManager(reinterpret_cast<uintptr_t>(visMgrPtr), false);
    }
    if (*g_visDtorHook) {
        g_visDtorHook->call<void>(visMgrPtr);
    }
}

void OnRadiosityWaitMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);

    const uintptr_t runtimePtr = ctx.r15;
    const uintptr_t handlePtr  = ctx.r14;
    if (!ru::seh::IsPlausibleUserPtr(runtimePtr) ||
        handlePtr != runtimePtr + kOffEnlightenJobHandle ||
        ctx.rbx != runtimePtr + kOffEnlightenMutex) {
        return;
    }

    // Always join synchronously during loading/level transitions, non-gameplay states, or Photo Mode.
    if (!ru::state::IsGameplaySimActive() ||
        ru::state::IsLoadingBurstWindowActive() ||
        ru::state::IsPhotoModeActive()) {
        g_radiosityDeferState = RadiosityDeferState{};
        return;
    }

    uintptr_t h0 = 0u;
    uintptr_t h1 = 0u;
    uintptr_t h2 = 0u;
    if (!ru::seh::SafeReadPtr(handlePtr + 0x00ULL, h0) ||
        !ru::seh::SafeReadPtr(handlePtr + 0x08ULL, h1) ||
        !ru::seh::SafeReadPtr(handlePtr + 0x10ULL, h2)) {
        return;
    }

    if (g_radiosityDeferState.runtimePtr != runtimePtr ||
        g_radiosityDeferState.handle0 != h0 ||
        g_radiosityDeferState.handle1 != h1 ||
        g_radiosityDeferState.handle2 != h2) {
        g_radiosityDeferState.runtimePtr = runtimePtr;
        g_radiosityDeferState.handle0    = h0;
        g_radiosityDeferState.handle1    = h1;
        g_radiosityDeferState.handle2    = h2;
        g_radiosityDeferState.deferCount = 0u;
    }

    const float rawDt = ru::state::GetSmoothedFrameDelta();
    const float dt    = (rawDt > 0.001f) ? rawDt : (1.0f / 30.0f);
    const uint32_t maxDefers = std::clamp<uint32_t>(
        static_cast<uint32_t>(std::lround(kTargetMaxRadiosityDeferSec / dt)),
        kMinDefersPerRadiosityJob,
        kMaxDefersPerRadiosityJobCap);

    if (g_radiosityDeferState.deferCount < maxDefers) {
        ++g_radiosityDeferState.deferCount;
        // Skip blocking waitForJob + atlas upload + re-dispatch for this frame;
        // jump directly to 0x14068EECD to release EnlightenRuntime::m_mutex (rbx) cleanly.
        ctx.rip = kAddrRadiosityUnlockExit;
    } else {
        g_radiosityDeferState = RadiosityDeferState{};
    }
}

void RecordDirtyEnlightenEntity(uintptr_t runtimeAddr, uintptr_t entityAddr) noexcept {
    AcquireSRWLockExclusive(&g_dirtyEnlightenLock);
    bool found = false;
    for (size_t i = 0u; i < g_dirtyEnlightenCount; ++i) {
        if (g_dirtyEnlightenEntries[i].runtime == runtimeAddr &&
            g_dirtyEnlightenEntries[i].entity == entityAddr) {
            found = true;
            break;
        }
    }
    if (!found) {
        if (g_dirtyEnlightenCount < kMaxDirtyEnlightenEntries) {
            g_dirtyEnlightenEntries[g_dirtyEnlightenCount++] = { runtimeAddr, entityAddr };
        } else {
            g_dirtyEnlightenOverflow = true;
        }
    }
    ReleaseSRWLockExclusive(&g_dirtyEnlightenLock);
}

void RemoveDirtyEnlightenEntity(uintptr_t runtimeAddr, uintptr_t entityAddr) noexcept {
    AcquireSRWLockExclusive(&g_dirtyEnlightenLock);
    for (size_t i = 0u; i < g_dirtyEnlightenCount;) {
        if (g_dirtyEnlightenEntries[i].runtime == runtimeAddr &&
            g_dirtyEnlightenEntries[i].entity == entityAddr) {
            g_dirtyEnlightenEntries[i] = g_dirtyEnlightenEntries[--g_dirtyEnlightenCount];
        } else {
            ++i;
        }
    }
    ReleaseSRWLockExclusive(&g_dirtyEnlightenLock);
}

void RemoveAllDirtyEnlightenForRuntime(uintptr_t runtimeAddr) noexcept {
    AcquireSRWLockExclusive(&g_dirtyEnlightenLock);
    for (size_t i = 0u; i < g_dirtyEnlightenCount;) {
        if (g_dirtyEnlightenEntries[i].runtime == runtimeAddr) {
            g_dirtyEnlightenEntries[i] = g_dirtyEnlightenEntries[--g_dirtyEnlightenCount];
        } else {
            ++i;
        }
    }
    if (g_dirtyEnlightenCount == 0u) {
        g_dirtyEnlightenOverflow = false;
    }
    ReleaseSRWLockExclusive(&g_dirtyEnlightenLock);
}

size_t PopDirtyEnlightenForRuntime(
    uintptr_t runtimeAddr,
    std::array<uintptr_t, kMaxDirtyEnlightenEntries>& outEntities,
    bool& outOverflow) noexcept {
    size_t popped = 0u;
    AcquireSRWLockExclusive(&g_dirtyEnlightenLock);
    outOverflow = g_dirtyEnlightenOverflow;
    for (size_t i = 0u; i < g_dirtyEnlightenCount;) {
        if (g_dirtyEnlightenEntries[i].runtime == runtimeAddr) {
            if (popped < outEntities.size()) {
                outEntities[popped++] = g_dirtyEnlightenEntries[i].entity;
            } else {
                outOverflow = true;
            }
            g_dirtyEnlightenEntries[i] = g_dirtyEnlightenEntries[--g_dirtyEnlightenCount];
        } else {
            ++i;
        }
    }
    if (g_dirtyEnlightenCount == 0u) {
        g_dirtyEnlightenOverflow = false;
    }
    ReleaseSRWLockExclusive(&g_dirtyEnlightenLock);
    return popped;
}

void __fastcall Hooked_AddDynamicEnlightenEntity(void* runtimePtr, void* entityPtr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);
    g_addDynEnlightenHook->call<void>(runtimePtr, entityPtr);
    const uintptr_t runtimeAddr = reinterpret_cast<uintptr_t>(runtimePtr);
    const uintptr_t entityAddr  = reinterpret_cast<uintptr_t>(entityPtr);
    if (ru::seh::IsPlausibleUserPtr(runtimeAddr) && ru::seh::IsPlausibleUserPtr(entityAddr)) {
        RecordDirtyEnlightenEntity(runtimeAddr, entityAddr);
    }
}

bool CopySysMatIdsSeh(const uint64_t* src, uint64_t* dst, uint32_t count) noexcept {
    __try {
        std::memcpy(dst, src, static_cast<size_t>(count) * sizeof(uint64_t));
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        return false;
    }
}

bool UpdateClusterWorkspaceDirectSeh(
    uintptr_t inputWsPtr,
    const uint64_t* sysMatIds,
    uint32_t sysMatCount,
    bool sysMatIdsSorted,
    uintptr_t bucketsPtr,
    uint32_t bucketCount,
    const float* defaultColor,
    const float* skyColor,
    bool updateAllMaterials,
    bool skyChanged,
    const uint64_t* changedMatIds,
    size_t changedMatCount,
    bool emissiveEnable,
    bool& outAnyByteChanged) noexcept {
    outAnyByteChanged = false;
    if (!sysMatIds || sysMatCount == 0u || sysMatCount > 65536u) {
        return false;
    }
    __try {
        const auto* wsBase = reinterpret_cast<const uint8_t*>(inputWsPtr);
        const uint64_t guidLo = *reinterpret_cast<const uint64_t*>(wsBase + 0x20ULL);
        const uint64_t guidHi = *reinterpret_cast<const uint64_t*>(wsBase + 0x28ULL);
        const uint64_t invalidLo = *reinterpret_cast<const uint64_t*>(kAddrGeoGuidInvalidLo);
        const uint64_t invalidHi = *reinterpret_cast<const uint64_t*>(kAddrGeoGuidInvalidHi);
        if (guidLo == invalidLo && guidHi == invalidHi) {
            return false;
        }

        const uint32_t objSize    = *reinterpret_cast<const uint32_t*>(wsBase + 0x00ULL);
        const uint32_t wsMatCount = *reinterpret_cast<const uint32_t*>(wsBase + 0x04ULL);
        if (objSize < 0x30u || wsMatCount == 0u || wsMatCount > 65535u) {
            return false;
        }

        const uint32_t idsOff   = *reinterpret_cast<const uint32_t*>(wsBase + 0x0CULL);
        const uint32_t constOff = *reinterpret_cast<const uint32_t*>(wsBase + 0x10ULL);
        const uint32_t areaOff  = *reinterpret_cast<const uint32_t*>(wsBase + 0x14ULL);
        if (idsOff < 0x30u || constOff < 0x30u || areaOff < 0x30u) {
            return false;
        }

        const uint64_t matCount64 = static_cast<uint64_t>(wsMatCount);
        const uint64_t objSize64  = static_cast<uint64_t>(objSize);
        if (static_cast<uint64_t>(idsOff) + matCount64 * 8ULL > objSize64 ||
            static_cast<uint64_t>(constOff) + matCount64 * 16ULL > objSize64 ||
            static_cast<uint64_t>(areaOff) + matCount64 * 16ULL > objSize64) {
            return false;
        }

        const auto* wsMatIds    = reinterpret_cast<const uint64_t*>(inputWsPtr + idsOff);
        auto* wsConstColors     = reinterpret_cast<float*>(inputWsPtr + constOff);
        auto* wsAreaColors      = reinterpret_cast<float*>(inputWsPtr + areaOff);
        const auto* buckets     = reinterpret_cast<const uintptr_t*>(bucketsPtr);

        bool anyChanged = false;
        // wsMatCount <= 65535 guarantees idx (0..65534) never hits the 0xFFFF invalid sentinel.
        for (uint32_t idx = 0u; idx < wsMatCount; ++idx) {
            const uint64_t matId = wsMatIds[idx];
            if (!updateAllMaterials) {
                bool match = skyChanged && (matId == kEnlightenSkyMaterialId);
                if (!match) {
                    for (size_t c = 0u; c < changedMatCount; ++c) {
                        if (changedMatIds[c] == matId) {
                            match = true;
                            break;
                        }
                    }
                }
                if (!match) {
                    continue;
                }
            }
            bool inSystem = false;
            if (sysMatIdsSorted) {
                inSystem = std::binary_search(sysMatIds, sysMatIds + sysMatCount, matId);
            } else {
                for (uint32_t s = 0u; s < sysMatCount; ++s) {
                    if (sysMatIds[s] == matId) {
                        inSystem = true;
                        break;
                    }
                }
            }
            if (!inSystem) {
                continue;
            }

            uintptr_t node = buckets[static_cast<uint32_t>(matId) % bucketCount];
            uintptr_t matDataPtr = 0ULL;
            for (uint32_t step = 0u; step < 4096u && node != 0ULL; ++step) {
                if (!ru::seh::IsPlausibleUserPtr(node)) {
                    break;
                }
                const uint64_t nodeKey = *reinterpret_cast<const uint64_t*>(node);
                if (nodeKey == matId) {
                    matDataPtr = *reinterpret_cast<const uintptr_t*>(node + 0x08ULL);
                    break;
                }
                node = *reinterpret_cast<const uintptr_t*>(node + 0x10ULL);
            }

            alignas(16) float color[4]{};
            if (matDataPtr != 0ULL && ru::seh::IsPlausibleUserPtr(matDataPtr)) {
                const auto* matRgb = reinterpret_cast<const float*>(matDataPtr);
                color[0] = matRgb[0];
                color[1] = matRgb[1];
                color[2] = matRgb[2];
                color[3] = 1.0f;
            } else {
                color[0] = defaultColor[0];
                color[1] = defaultColor[1];
                color[2] = defaultColor[2];
                color[3] = 0.0f;
            }

            if (matId == kEnlightenSkyMaterialId) {
                color[0] = skyColor[0];
                color[1] = skyColor[1];
                color[2] = skyColor[2];
            } else {
                color[0] = (color[0] > 0.0f) ? std::sqrt(color[0]) : 0.0f;
                color[1] = (color[1] > 0.0f) ? std::sqrt(color[1]) : 0.0f;
                color[2] = (color[2] > 0.0f) ? std::sqrt(color[2]) : 0.0f;
            }

            float* dstConst = wsConstColors + static_cast<size_t>(idx) * 4u;
            if (std::memcmp(dstConst, color, sizeof(color)) != 0) {
                std::memcpy(dstConst, color, sizeof(color));
                anyChanged = true;
            }

            alignas(16) float emColor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
            if (emissiveEnable &&
                matDataPtr != 0ULL &&
                ru::seh::IsPlausibleUserPtr(matDataPtr) &&
                *reinterpret_cast<const uint8_t*>(matDataPtr + 0x28ULL) != 0u) {
                emColor[0] = color[0];
                emColor[1] = color[1];
                emColor[2] = color[2];
                emColor[3] = color[3];
            }

            float* dstArea = wsAreaColors + static_cast<size_t>(idx) * 4u;
            if (std::memcmp(dstArea, emColor, sizeof(emColor)) != 0) {
                std::memcpy(dstArea, emColor, sizeof(emColor));
                anyChanged = true;
            }
        }

        outAnyByteChanged = anyChanged;
        return true;
    } __except (1 /* EXCEPTION_EXECUTE_HANDLER */) {
        outAnyByteChanged = false;
        return false;
    }
}

void ApplyRadiosityMaterialOverridesFast(
    uintptr_t dbAddr,
    uintptr_t shaderDbAddr,
    const float* defaultColor,
    const float* skyColor,
    bool updateAllMaterials,
    bool skyChanged,
    const uint64_t* changedMatIds,
    size_t changedMatCount,
    bool forceRebuildWorkspace,
    bool emissiveEnable) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(dbAddr) || !ru::seh::IsPlausibleUserPtr(shaderDbAddr)) {
        return;
    }

    uint32_t systemCount = 0u;
    uintptr_t systemsBase = 0ULL;
    if (!ru::seh::SafeReadU32(dbAddr + 0x50ULL, systemCount) ||
        systemCount == 0u ||
        !ru::seh::SafeReadPtr(dbAddr + 0x58ULL, systemsBase) ||
        !ru::seh::IsPlausibleUserPtr(systemsBase)) {
        return;
    }

    uintptr_t bucketsPtr = 0ULL;
    uint32_t bucketCount = 0u;
    if (!ru::seh::SafeReadPtr(shaderDbAddr + 0x38ULL, bucketsPtr) ||
        !ru::seh::SafeReadU32(shaderDbAddr + 0x40ULL, bucketCount) ||
        bucketCount == 0u ||
        !ru::seh::IsPlausibleUserPtr(bucketsPtr)) {
        return;
    }

    auto endWorkspace = reinterpret_cast<FnEndClusterAlbedoWorkspace>(kAddrEndClusterAlbedoWorkspace);

    for (uint32_t sysIdx = 0u; sysIdx < systemCount; ++sysIdx) {
        const uintptr_t inst = systemsBase + static_cast<size_t>(sysIdx) * kStrideEnlightenSystemInst;
        uintptr_t sysData = 0ULL;
        if (!ru::seh::SafeReadPtr(inst + 0x08ULL, sysData) || !ru::seh::IsPlausibleUserPtr(sysData)) {
            continue;
        }
        uintptr_t skipFlag = 0ULL;
        uint32_t matCount = 0u;
        uintptr_t sysMatIdsPtr = 0ULL;
        uintptr_t inputWsPtr = 0ULL;
        if (!ru::seh::SafeReadPtr(sysData + 0x48ULL, skipFlag) || skipFlag != 0ULL ||
            !ru::seh::SafeReadU32(sysData + 0x2CULL, matCount) || matCount == 0u ||
            !ru::seh::SafeReadPtr(sysData + 0x38ULL, sysMatIdsPtr) || !ru::seh::IsPlausibleUserPtr(sysMatIdsPtr) ||
            !ru::seh::SafeReadPtr(sysData + 0x60ULL, inputWsPtr) || !ru::seh::IsPlausibleUserPtr(inputWsPtr)) {
            continue;
        }

        const uint64_t* lookupMatIds = reinterpret_cast<const uint64_t*>(sysMatIdsPtr);
        bool lookupSorted = false;
        uint64_t sortedSysMatIds[1024];
        if (matCount > 16u && matCount <= 1024u) {
            uint32_t wsMatCount = 0u;
            if (ru::seh::SafeReadU32(inputWsPtr + 0x04ULL, wsMatCount) && wsMatCount > 16u) {
                if (CopySysMatIdsSeh(lookupMatIds, sortedSysMatIds, matCount)) {
                    std::sort(sortedSysMatIds, sortedSysMatIds + matCount);
                    lookupMatIds = sortedSysMatIds;
                    lookupSorted = true;
                }
            }
        }

        bool anyByteChanged = false;
        const bool ok = UpdateClusterWorkspaceDirectSeh(
            inputWsPtr,
            lookupMatIds,
            matCount,
            lookupSorted,
            bucketsPtr,
            bucketCount,
            defaultColor,
            skyColor,
            updateAllMaterials,
            skyChanged,
            changedMatIds,
            changedMatCount,
            emissiveEnable,
            anyByteChanged);
        if (ok && (anyByteChanged || forceRebuildWorkspace)) {
            uintptr_t clusterWsPtr = 0ULL;
            if (ru::seh::SafeReadPtr(inst + 0x98ULL, clusterWsPtr) && clusterWsPtr != 0ULL) {
                endWorkspace(reinterpret_cast<void*>(clusterWsPtr), reinterpret_cast<void*>(inputWsPtr));
            }
        }
    }
}

void __fastcall Hooked_SyncRadiosityModifiers(void* selfPtr, int8_t skyDirtyMode) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);
    const uintptr_t selfAddr = reinterpret_cast<uintptr_t>(selfPtr);
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return;
    }

    uintptr_t shaderDbAddr = 0ULL;
    if (!ru::seh::SafeReadPtr(selfAddr + kOffEnlightenShaderDb, shaderDbAddr) || shaderDbAddr == 0ULL) {
        return;
    }

    uint8_t preDrainDirtyByte = 0u;
    (void)ru::seh::SafeReadU8(shaderDbAddr + 0x28ULL, preDrainDirtyByte);
    const bool externalShaderDbDirty = (preDrainDirtyByte != 0u);

    std::array<uint64_t, kMaxChangedEnlightenMatIds> changedMatIds{};
    size_t changedMatCount = 0u;
    bool changedMatOverflow = false;

    // Drain pending radiosity modifiers into shaderDb's material table and record only changed keys.
    uintptr_t modBeg = 0ULL;
    uintptr_t modEnd = 0ULL;
    if (ru::seh::SafeReadPtr(selfAddr + kOffEnlightenModifiersBeg, modBeg) &&
        ru::seh::SafeReadPtr(selfAddr + kOffEnlightenModifiersEnd, modEnd) &&
        modEnd > modBeg &&
        ru::seh::IsPlausibleUserPtr(modBeg)) {
        const size_t modCount = (modEnd - modBeg) / kStrideEnlightenModifier;
        uint32_t matCount = 0u;
        uintptr_t matBlob = 0ULL;
        if (ru::seh::SafeReadU32(shaderDbAddr + 0x18ULL, matCount) &&
            ru::seh::SafeReadPtr(shaderDbAddr + 0x20ULL, matBlob) &&
            matCount > 0u &&
            ru::seh::IsPlausibleUserPtr(matBlob)) {
            for (size_t i = 0u; i < modCount; ++i) {
                const uintptr_t modAddr = modBeg + i * kStrideEnlightenModifier;
                uint64_t modKey = 0ULL;
                if (!ru::seh::SafeReadPtr(modAddr + 0x20ULL, modKey)) {
                    continue;
                }
                for (uint32_t j = 0u; j < matCount; ++j) {
                    const uintptr_t entryAddr = matBlob + static_cast<size_t>(j) * kStrideEnlightenModifier;
                    uint64_t entryKey = 0ULL;
                    if (ru::seh::SafeReadPtr(entryAddr + 0x20ULL, entryKey) && entryKey == modKey) {
                        const uint8_t newEm = *reinterpret_cast<const uint8_t*>(modAddr + 0x28ULL);
                        const uint8_t oldEm = *reinterpret_cast<const uint8_t*>(entryAddr + 0x28ULL);
                        const bool rgbChanged = std::memcmp(
                            reinterpret_cast<const void*>(entryAddr),
                            reinterpret_cast<const void*>(modAddr),
                            16u) != 0;
                        if (rgbChanged || newEm != oldEm) {
                            if (rgbChanged) {
                                std::memcpy(
                                    reinterpret_cast<void*>(entryAddr),
                                    reinterpret_cast<const void*>(modAddr),
                                    16u);
                            }
                            if (newEm != oldEm) {
                                *reinterpret_cast<uint8_t*>(entryAddr + 0x28ULL) = newEm;
                            }
                            bool alreadyListed = false;
                            for (size_t c = 0u; c < changedMatCount; ++c) {
                                if (changedMatIds[c] == modKey) {
                                    alreadyListed = true;
                                    break;
                                }
                            }
                            if (!alreadyListed) {
                                if (changedMatCount < kMaxChangedEnlightenMatIds) {
                                    changedMatIds[changedMatCount++] = modKey;
                                } else {
                                    changedMatOverflow = true;
                                }
                            }
                        }
                        break;
                    }
                }
            }
        }
        *reinterpret_cast<uintptr_t*>(selfAddr + kOffEnlightenModifiersEnd) = modBeg;
    }

    std::array<uintptr_t, kMaxDirtyEnlightenEntries> localDirty{};
    bool overflowed = false;
    const size_t localDirtyCount = PopDirtyEnlightenForRuntime(selfAddr, localDirty, overflowed);

    uintptr_t settingsAddr = 0ULL;
    (void)ru::seh::SafeReadPtr(selfAddr + kOffEnlightenSettings, settingsAddr);
    uint8_t forceAlbedoByte = 0u;
    if (settingsAddr != 0ULL && ru::seh::IsPlausibleUserPtr(settingsAddr)) {
        (void)ru::seh::SafeReadU8(settingsAddr + 0x89ULL, forceAlbedoByte);
    }

    const bool fullAll = (forceAlbedoByte != 0u) ||
                         externalShaderDbDirty ||
                         changedMatOverflow ||
                         (skyDirtyMode != 0 && skyDirtyMode != 1) ||
                         overflowed;
    const bool skyChanged = (skyDirtyMode == 1);
    const bool hasFilteredMats = (!fullAll) && (changedMatCount > 0u || skyChanged);

    if ((fullAll || hasFilteredMats || localDirtyCount > 0u) &&
        settingsAddr != 0ULL &&
        ru::seh::IsPlausibleUserPtr(settingsAddr)) {
        const auto* defaultColor = reinterpret_cast<const float*>(settingsAddr + 0x20ULL);
        const auto* skyColor     = reinterpret_cast<const float*>(selfAddr + kOffEnlightenSkyColor);
        uint8_t emissiveByte = 0u;
        (void)ru::seh::SafeReadU8(settingsAddr + 0x8CULL, emissiveByte);
        const bool emissiveEnable = (emissiveByte != 0u);

        const bool paceNewEntities =
            (!fullAll) &&
            (localDirtyCount > 1u) &&
            ru::state::IsGameplaySimActive() &&
            !ru::state::IsLoadingBurstWindowActive();
        int64_t paceStartQpc  = 0;
        int64_t paceBudgetQpc = 0;
        if (paceNewEntities) {
            LARGE_INTEGER freq{};
            LARGE_INTEGER now{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&now);
            paceStartQpc  = now.QuadPart;
            paceBudgetQpc = freq.QuadPart / 2000; // 0.5 ms budget per frame
        }
        size_t processedNewEntities = 0u;

        uintptr_t entBeg = 0ULL;
        uintptr_t entEnd = 0ULL;
        if (ru::seh::SafeReadPtr(selfAddr + kOffEnlightenDynEntitiesBeg, entBeg) &&
            ru::seh::SafeReadPtr(selfAddr + kOffEnlightenDynEntitiesEnd, entEnd) &&
            entEnd > entBeg &&
            ru::seh::IsPlausibleUserPtr(entBeg)) {
            const size_t entCount = (entEnd - entBeg) / sizeof(uintptr_t);
            for (size_t i = 0u; i < entCount; ++i) {
                uintptr_t entityAddr = 0ULL;
                if (!ru::seh::SafeReadPtr(entBeg + i * sizeof(uintptr_t), entityAddr) ||
                    !ru::seh::IsPlausibleUserPtr(entityAddr)) {
                    continue;
                }
                uintptr_t disabledPtr = 0ULL;
                if (!ru::seh::SafeReadPtr(entityAddr + 0x50ULL, disabledPtr) || disabledPtr != 0ULL) {
                    continue;
                }
                bool isNewlyAddedDirty = false;
                for (size_t d = 0u; d < localDirtyCount; ++d) {
                    if (localDirty[d] == entityAddr) {
                        isNewlyAddedDirty = true;
                        break;
                    }
                }
                if (paceNewEntities && isNewlyAddedDirty && processedNewEntities >= 1u) {
                    LARGE_INTEGER now{};
                    QueryPerformanceCounter(&now);
                    if (now.QuadPart - paceStartQpc >= paceBudgetQpc) {
                        RecordDirtyEnlightenEntity(selfAddr, entityAddr);
                        continue;
                    }
                }
                const bool updateAllForEntity = fullAll || isNewlyAddedDirty;
                if (updateAllForEntity || hasFilteredMats) {
                    uintptr_t dbAddr = 0ULL;
                    if (ru::seh::SafeReadPtr(entityAddr + 0x30ULL, dbAddr) && dbAddr != 0ULL) {
                        const bool forceRebuild = fullAll || isNewlyAddedDirty;
                        ApplyRadiosityMaterialOverridesFast(
                            dbAddr,
                            shaderDbAddr,
                            defaultColor,
                            skyColor,
                            updateAllForEntity,
                            skyChanged,
                            changedMatIds.data(),
                            changedMatCount,
                            forceRebuild,
                            emissiveEnable);
                    }
                    if (isNewlyAddedDirty) {
                        ++processedNewEntities;
                    }
                }
            }
        }
    }

    *reinterpret_cast<uint8_t*>(shaderDbAddr + 0x28ULL) = 0u;
}

void OnEnlightenRemoveDbWaitMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);
    const uintptr_t runtimeAddr = ctx.rdi;
    if (ru::seh::IsPlausibleUserPtr(runtimeAddr)) {
        RemoveDirtyEnlightenEntity(runtimeAddr, ctx.r12);
    }
    if (g_waitForJobVerified.load(std::memory_order_acquire) &&
        ru::seh::IsPlausibleUserPtr(runtimeAddr)) {
        // m_mutex (+0xD70) is already locked by 0x14069100D, so EnlightenRuntime::update
        // cannot launch any new job until removeDatabase completes; joining here guarantees
        // no deferred radiosity worker can read freed EnlightenDatabase buffers.
        auto waitForJob = reinterpret_cast<FnJobManagerWaitForJob>(kAddrJobManagerWaitForJob);
        waitForJob(reinterpret_cast<uint8_t*>(runtimeAddr) + kOffEnlightenJobHandle);
    }
}

void __fastcall Hooked_EnlightenRuntimeDtor(void* runtimePtr) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);
    const uintptr_t runtimeAddr = reinterpret_cast<uintptr_t>(runtimePtr);
    if (ru::seh::IsPlausibleUserPtr(runtimeAddr)) {
        RemoveAllDirtyEnlightenForRuntime(runtimeAddr);
    }
    if (g_waitForJobVerified.load(std::memory_order_acquire) &&
        ru::seh::IsPlausibleUserPtr(runtimeAddr)) {
        // Ensure any deferred in-flight radiosity job finishes before ~EnlightenRuntime frees
        // its input/sky workspace buffers at +0x180 and +0x3F8..+0x470.
        auto waitForJob = reinterpret_cast<FnJobManagerWaitForJob>(kAddrJobManagerWaitForJob);
        waitForJob(reinterpret_cast<uint8_t*>(runtimePtr) + kOffEnlightenJobHandle);
    }
    if (*g_enlightenDtorHook) {
        g_enlightenDtorHook->call<void>(runtimePtr);
    }
}

} // namespace

uint32_t ComputeCpuSimdFlagsOnce() noexcept {
    int info[4]{};
    __cpuidex(info, 1, 0);
    const uint32_t ecx = static_cast<uint32_t>(info[2]);
    const uint32_t edx = static_cast<uint32_t>(info[3]);
    uint32_t flags = 0u;
    if ((edx & (1u << 23)) != 0u) flags |= (1u << 0); // MMX
    if ((edx & (1u << 25)) != 0u) flags |= (1u << 1); // SSE
    if ((edx & (1u << 26)) != 0u) flags |= (1u << 2); // SSE2
    if ((ecx & (1u <<  0)) != 0u) flags |= (1u << 3); // SSE3
    if ((ecx & (1u <<  9)) != 0u) flags |= (1u << 4); // SSSE3
    if ((ecx & (1u << 19)) != 0u) flags |= (1u << 5); // SSE4.1
    if ((ecx & (1u << 20)) != 0u) flags |= (1u << 6); // SSE4.2

    const bool osXsave = (ecx & (1u << 27)) != 0u;
    bool osAvxEnabled = false;
    if (osXsave) {
        const unsigned long long xcr0 = _xgetbv(0);
        osAvxEnabled = (xcr0 & 0x6ULL) == 0x6ULL;
    }
    if (osAvxEnabled) {
        if ((ecx & (1u << 28)) != 0u) flags |= (1u << 8);  // AVX
        if ((ecx & (1u << 29)) != 0u) flags |= (1u << 9);  // F16C
        if ((ecx & (1u << 12)) != 0u) flags |= (1u << 10); // FMA3
    }

    __cpuidex(info, static_cast<int>(0x80000000u), 0);
    if (static_cast<uint32_t>(info[0]) >= 0x80000001u) {
        __cpuidex(info, static_cast<int>(0x80000001u), 0);
        const uint32_t extEcx = static_cast<uint32_t>(info[2]);
        if (osAvxEnabled && (extEcx & (1u << 16)) != 0u) {
            flags |= (1u << 7); // FMA4
        }
    }
    return flags;
}

uint32_t __fastcall Hooked_DetectCpuSimdFlags() {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeEnlightenCalls);
    // Cache CPUID result once and validate OS AVX support via _xgetbv(0).
    uint32_t cached = g_cachedCpuSimdFlags.load(std::memory_order_acquire);
    if (cached == 0xFFFFFFFFu) {
        cached = ComputeCpuSimdFlagsOnce();
        g_cachedCpuSimdFlags.store(cached, std::memory_order_release);
    }
    return cached;
}

void InstallEnlightenFix() {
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

    // Replace blocking EnlightenPointLightVisibility MAP_READ drain with 4-slot async staging ring.
    static constexpr uint8_t kSigVisCopyMid[12] = {
        0x4C, 0x8B, 0xC0, // mov r8, rax
        0x48, 0x8B, 0xD3, // mov rdx, rbx
        0x49, 0x8B, 0xCF, // mov rcx, r15
        0xFF, 0x57, 0x60, // call [rdi + 0x60]
    };
    static constexpr uint8_t kSigVisGetOrUpdate[16] = {
        0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x4C, 0x8B,
        0x41, 0x40, 0x44, 0x0F, 0xB7, 0xCA, 0x48, 0x8B,
    };
    static constexpr uint8_t kSigVisDtor[16] = {
        0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83,
        0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE,
    };

    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrVisCopyMidSite,
            kAddrVisCopyFuncBegin,
            kAddrVisCopyFuncEnd,
            "EnlightenFix::VisCopy",
            true)) {
        ru::hooks::HookTransaction visTx;
        visTx.SetDrainCounter(&g_activeEnlightenCalls, 200);
        const bool visOk =
            visTx.AddMidVerified(
                g_visCopyMidHook,
                kAddrVisCopyMidSite,
                kSigVisCopyMid,
                sizeof(kSigVisCopyMid),
                &OnVisCopyMid,
                "EnlightenFix::VisCopy") &&
            visTx.AddInlineVerified(
                g_visGetOrUpdateHook,
                kAddrVisGetOrUpdateBegin,
                kAddrVisGetOrUpdateEnd,
                kSigVisGetOrUpdate,
                sizeof(kSigVisGetOrUpdate),
                reinterpret_cast<void*>(&Hooked_GetOrUpdateGpuVisibility),
                "EnlightenFix::GetOrUpdateGpuVisibility",
                true) &&
            visTx.AddInlineVerified(
                g_visDtorHook,
                kAddrVisDtorBegin,
                kAddrVisDtorEnd,
                kSigVisDtor,
                sizeof(kSigVisDtor),
                reinterpret_cast<void*>(&Hooked_VisManagerDtor),
                "EnlightenFix::VisManagerDtor",
                true);

        if (visOk) {
            visTx.Commit();
            log::Info("EnlightenFix: 4-slot async spotlight visibility staging ring armed (copy=0x%llX, read=0x%llX).",
                      static_cast<unsigned long long>(kAddrVisCopyMidSite),
                      static_cast<unsigned long long>(kAddrVisGetOrUpdateBegin));
        } else {
            visTx.Rollback();
            log::Warn("EnlightenFix: spotlight visibility ring verification failed; rolled back.");
        }
    }

    // Defer blocking EnlightenRuntime::update radiosity waitForJob by up to 3 frames during gameplay.
    static constexpr uint8_t kSigRadiosityWaitSite[8] = {
        0x49, 0x8B, 0xCE,                   // mov rcx, r14
        0xE8, 0xB1, 0x60, 0xAA, 0xFF,       // call JobManager::waitForJob
    };
    static constexpr uint8_t kSigRadiosityUnlockExit[13] = {
        0x48, 0x85, 0xDB,                   // test rbx, rbx
        0x74, 0x08,                         // je 0x14068eeda
        0x48, 0x8B, 0xCB,                   // mov rcx, rbx
        0xE8, 0xB6, 0x59, 0xAD, 0xFF,       // call Mutex::unlock
    };
    static constexpr uint8_t kSigEnlightenDtor[16] = {
        0x48, 0x89, 0x4C, 0x24, 0x08, 0x55, 0x56, 0x57,
        0x48, 0x83, 0xEC, 0x30, 0x48, 0xC7, 0x44, 0x24,
    };
    static constexpr uint8_t kSigWaitForJob[16] = {
        0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B,
        0xD9, 0xE8, 0x22, 0xE3, 0x5D, 0x00, 0x84, 0xC0,
    };
    static constexpr uint8_t kSigRemoveDbWaitMid[9] = {
        0x48, 0x8B, 0x87, 0x08, 0x01, 0x00, 0x00, // mov rax, [rdi + 0x108]
        0x33, 0xED,                               // xor ebp, ebp
    };

    const bool waitTargetOk =
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrRadiosityWaitSite, kAddrEnlightenUpdateBegin, kAddrEnlightenUpdateEnd, "EnlightenRuntime::update", true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrEnlightenRemoveDbWaitMid, kAddrEnlightenRemoveDbChunkBeg, kAddrEnlightenRemoveDbChunkEnd, "EnlightenRuntime::removeDatabase", true) &&
        ru::hooks::VerifyFunctionPdata(
            kAddrJobManagerWaitForJob, kAddrJobManagerWaitForJobEnd, "JobManager::waitForJob", true) &&
        mem::IsMemoryReadable(kAddrRadiosityUnlockExit, sizeof(kSigRadiosityUnlockExit)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrRadiosityUnlockExit), kSigRadiosityUnlockExit, sizeof(kSigRadiosityUnlockExit)) == 0 &&
        mem::IsMemoryReadable(kAddrJobManagerWaitForJob, sizeof(kSigWaitForJob)) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrJobManagerWaitForJob), kSigWaitForJob, sizeof(kSigWaitForJob)) == 0;

    if (waitTargetOk) {
        g_radiosityDeferState = RadiosityDeferState{};
        g_waitForJobVerified.store(true, std::memory_order_release);
        ru::hooks::HookTransaction radTx;
        radTx.SetDrainCounter(&g_activeEnlightenCalls, 200);
        const bool radOk =
            radTx.AddInlineVerified(
                g_enlightenDtorHook,
                kAddrEnlightenDtorBegin,
                kAddrEnlightenDtorEnd,
                kSigEnlightenDtor,
                sizeof(kSigEnlightenDtor),
                reinterpret_cast<void*>(&Hooked_EnlightenRuntimeDtor),
                "EnlightenFix::RuntimeDtorWait",
                true) &&
            radTx.AddMidVerified(
                g_enlightenRemoveDbMidHook,
                kAddrEnlightenRemoveDbWaitMid,
                kSigRemoveDbWaitMid,
                sizeof(kSigRemoveDbWaitMid),
                &OnEnlightenRemoveDbWaitMid,
                "EnlightenFix::RemoveDatabaseWait") &&
            radTx.AddMidVerified(
                g_radiosityWaitMidHook,
                kAddrRadiosityWaitSite,
                kSigRadiosityWaitSite,
                sizeof(kSigRadiosityWaitSite),
                &OnRadiosityWaitMid,
                "EnlightenFix::RadiosityWaitDefer");

        if (radOk) {
            radTx.Commit();
            log::Info("EnlightenFix: non-blocking EnlightenRuntime::update radiosity defer armed (maxDefers=%u..%u (100ms), waitSite=0x%llX).",
                      kMinDefersPerRadiosityJob,
                      kMaxDefersPerRadiosityJobCap,
                      static_cast<unsigned long long>(kAddrRadiosityWaitSite));
        } else {
            radTx.Rollback();
            g_waitForJobVerified.store(false, std::memory_order_release);
            log::Warn("EnlightenFix: non-blocking EnlightenRuntime::update verification failed; rolled back.");
        }
    }

    // Cache CPUID SIMD detection once with _xgetbv(0) OS AVX validation.
    bool cpuidOk = false;
    if (ru::hooks::VerifyFunctionPdataAndPrologue(
            kAddrDetectCpuSimdStart,
            kAddrDetectCpuSimdEnd,
            kSigDetectCpuSimdProlog,
            sizeof(kSigDetectCpuSimdProlog),
            "Enlighten::DetectCpuSimdFlags")) {
        ru::hooks::HookTransaction cpuidTx;
        cpuidTx.SetDrainCounter(&g_activeEnlightenCalls, 200);
        if (cpuidTx.AddInlineVerified(
                g_detectCpuSimdHook,
                kAddrDetectCpuSimdStart,
                kAddrDetectCpuSimdEnd,
                kSigDetectCpuSimdProlog,
                sizeof(kSigDetectCpuSimdProlog),
                reinterpret_cast<void*>(&Hooked_DetectCpuSimdFlags),
                "Enlighten::DetectCpuSimdFlags(Cached)",
                true)) {
            cpuidTx.Commit();
            cpuidOk = true;
        }
    }
    log::Info("EnlightenFix: DetectCpuSimdFlags cache installed=%d.", cpuidOk ? 1 : 0);

    // Scope radiosity material override updates to newly added entities and replace powf(x, 0.5) with sqrt.
    static constexpr uint8_t kSigAddDynEnlighten[16] = {
        0x40, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x30,
        0x48, 0x8B, 0xF1, 0x48, 0x8B, 0xFA, 0x33, 0xED,
    };
    static constexpr uint8_t kSigAddDynEnlightenDirtyChunk[12] = {
        0xC6, 0x40, 0x28, 0x01,             // mov byte ptr [rax+0x28], 1
        0x48, 0x83, 0xC4, 0x30,             // add rsp, 0x30
        0x5F, 0x5E, 0x5D, 0xC3,             // pop rdi; pop rsi; pop rbp; ret
    };
    static constexpr uint8_t kNop4[4] = { 0x90, 0x90, 0x90, 0x90 };
    static constexpr uint8_t kSigSyncRadiosity[16] = {
        0x40, 0x53, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x48,
        0x48, 0x83, 0xB9, 0xC0, 0x03, 0x00, 0x00, 0x00,
    };
    static constexpr uint8_t kSigEndClusterAlbedoWs[16] = {
        0x48, 0x83, 0xEC, 0x28, 0x4C, 0x8B, 0xC2, 0x48,
        0x85, 0xD2, 0x75, 0x1F, 0x4C, 0x8D, 0x05, 0x6D,
    };

    const bool syncCalleesOk =
        ru::hooks::VerifyFunctionPdataAndPrologue(kAddrEndClusterAlbedoWorkspace, kAddrEndClusterAlbedoWsEnd, kSigEndClusterAlbedoWs, sizeof(kSigEndClusterAlbedoWs), "Enlighten::EndClusterAlbedoWorkspace", true) &&
        ru::mem::IsMemoryReadable(kAddrGeoGuidInvalidLo, 16u) &&
        ru::hooks::VerifyFunctionPdata(kAddrAddDynEnlightenDirtySite, kAddrAddDynEnlightenDirtyEnd, "EnlightenRuntime::addDynamicEnlightenEntity(dirtyChunk)", true) &&
        ru::hooks::VerifyPrologueBytes(kAddrAddDynEnlightenDirtySite, kSigAddDynEnlightenDirtyChunk, sizeof(kSigAddDynEnlightenDirtyChunk), "EnlightenRuntime::addDynamicEnlightenEntity(dirtyBytes)");

    if (syncCalleesOk) {
        ru::hooks::HookTransaction syncTx;
        syncTx.SetDrainCounter(&g_activeEnlightenCalls, 200);
        const bool syncOk =
            syncTx.AddInlineVerified(
                g_addDynEnlightenHook,
                kAddrAddDynEnlightenBegin,
                kAddrAddDynEnlightenEnd,
                kSigAddDynEnlighten,
                sizeof(kSigAddDynEnlighten),
                reinterpret_cast<void*>(&Hooked_AddDynamicEnlightenEntity),
                "EnlightenFix::AddDynamicEnlightenEntity",
                true) &&
            syncTx.AddInlineVerified(
                g_syncRadiosityHook,
                kAddrSyncRadiosityBegin,
                kAddrSyncRadiosityEnd,
                kSigSyncRadiosity,
                sizeof(kSigSyncRadiosity),
                reinterpret_cast<void*>(&Hooked_SyncRadiosityModifiers),
                "EnlightenFix::SyncRadiosityModifiers",
                true) &&
            syncTx.AddBytePatchVerified(
                kAddrAddDynEnlightenDirtySite,
                kSigAddDynEnlightenDirtyChunk,
                kNop4,
                sizeof(kNop4),
                "EnlightenFix::SkipGlobalShaderDbDirty");

        if (syncOk) {
            syncTx.Commit();
            log::Info("EnlightenFix: scoped syncRadiosityModifiers and sqrt material override armed.");
        } else {
            syncTx.Rollback();
            log::Warn("EnlightenFix: syncRadiosityModifiers verification failed; rolled back.");
        }
    }
}

} // namespace ru::frostbite
