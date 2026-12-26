// SPDX-License-Identifier: MIT
#include "display/SamplerBiasFix.h"
#include "display/JitterController.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000, ASLR off):
//   DxShaderContext::bindSamplersAndStaticTextures (entry 0x1405FEA80, loop .pdata 0x1405FEB73..0x1405FEDCE):
//     0x1405FEC4C: movss   xmm1, dword ptr [rdi + 0x18]  ; raw baked tier enum 0..4
//     0x1405FEC5B: movss   dword ptr [rbp - 0x44], xmm1  ; BUG: written raw to MaxAnisotropy
//     0x1405FEC97: movss   xmm1, dword ptr [rax + 0x38]  ; BUG: drops ShaderSystemSettings::MipmapBias
//     0x1405FECA9: mov     rax, qword ptr [rip + 0x17387e0]  ; post-clamp merge (target of 0x1405FED1F)
//     0x1405FECB0: lea     rcx, [rbx + 0x938]
//     0x1405FECB7: lea     r8,  [rbp - 0x58]             ; D3D11_SAMPLER_DESC*
//     0x1405FECC2: call    0x1405EF890                   ; sampler cache -> CreateSamplerState
//   Live registers at 0x1405FECA9:
//     rbx = DxShaderContext* ([rbx + 0x20] = active ShaderSystemSettings*, [rbx + 0x9F8] = view params)
//     rdi = reflected sampler entry ([rdi + 0x18] = raw baked tier enum 0..4)
//     rbp - 0x58 = stack D3D11_SAMPLER_DESC (-0x48 = MipLODBias, -0x44 = MaxAnisotropy)
//
//   Once-per-frame pre-baked sampler sync:
//     DxShaderSystem::beginFrame (0x1405FF490..0x1405FF526)
//     DxShaderDatabase::rebuildSamplers (0x14060B200)
constexpr uintptr_t kAddrBindSamplersLoopStart     = 0x1405FEB73ULL;
constexpr uintptr_t kAddrBindSamplersLoopEnd       = 0x1405FEDCEULL;
constexpr uintptr_t kAddrBindSamplersHook          = 0x1405FECA9ULL;
constexpr uintptr_t kAddrBeginFrame                = 0x1405FF490ULL;
constexpr uintptr_t kAddrBeginFrameEnd             = 0x1405FF526ULL;
constexpr uintptr_t kAddrRebuildSamplers           = 0x14060B200ULL;
constexpr uintptr_t kAddrMutexLock                 = 0x140162FC0ULL;
constexpr uintptr_t kAddrMutexUnlock               = 0x140164890ULL;

constexpr size_t kOffShaderSysDbsBegin             = 0x018ULL;
constexpr size_t kOffShaderSysDbsEnd               = 0x020ULL;
constexpr size_t kOffShaderSysSettings             = 0x0A8ULL;
constexpr size_t kOffShaderSysMutex                = 0x190ULL;

constexpr size_t kOffDxShaderContextSettings       = 0x20ULL;
constexpr size_t kOffDxShaderContextView           = 0x9F8ULL;
constexpr size_t kOffDispatchViewMipBias           = 0x38ULL;
constexpr size_t kOffReflectionSamplerTier         = 0x18ULL;

constexpr size_t kOffSettingsMipmapBias            = 0x34ULL;
constexpr size_t kOffSettingsForceMaxAnisotropy    = 0x38ULL;
constexpr size_t kOffSettingsMaxAnisotropyLow      = 0x3CULL;
constexpr size_t kOffSettingsMaxAnisotropyMedium   = 0x40ULL;
constexpr size_t kOffSettingsMaxAnisotropyHigh     = 0x44ULL;
constexpr size_t kOffSettingsMaxAnisotropyUltra    = 0x48ULL;

constexpr size_t kStackOffMipLodBias               = 0x48ULL; // rbp - 0x48
constexpr size_t kStackOffMaxAnisotropy            = 0x44ULL; // rbp - 0x44

constexpr uint32_t kMinAnisotropy                  = 1u;
constexpr uint32_t kMaxAnisotropy                  = 16u;
constexpr uint32_t kMaxShaderDatabases             = 256u;
constexpr float    kMinMipLodBias                  = -16.0f;
constexpr float    kMaxMipLodBias                  = 15.99f; // 0x417FD70A in 0x1405FED18

using FnBeginFrame      = uint64_t(__fastcall*)(void* self);
using FnRebuildSamplers = void(__fastcall*)(void* db);
using FnMutexOp         = void(__fastcall*)(void* mutex);

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<SafetyHookInline> g_beginFrameHook{};
ru::NoDestruct<SafetyHookMid>    g_bindSamplersHook{};
std::atomic<bool>                g_installed{false};
std::atomic<uint32_t>            g_activeHookCalls{0};
std::atomic<bool>                g_loggedFirstFix{false};
std::atomic<bool>                g_loggedFirstRebuild{false};

SRWLOCK                                g_samplerSyncLock   = SRWLOCK_INIT;
bool                                    g_hasBakedBias      = false;
float                                   g_lastBakedBias     = 0.0f;
uint64_t                                g_lastDbFingerprint = 0ULL;
ru::NoDestruct<std::vector<uintptr_t>>  g_syncedDbs{};

ru::seh::FaultSite g_beginFrameFault{"SamplerBiasFix::BeginFrameSync"};
ru::seh::FaultSite g_fixSamplerDescFault{"SamplerBiasFix::FixSamplerDesc"};

struct SamplerFixResult {
    uint32_t rawTier       = 0u;
    uint32_t maxAnisotropy = 1u;
    float    oldMipBias    = 0.0f;
    float    newMipBias    = 0.0f;
};

struct DbSliceInfo {
    uintptr_t begin       = 0ULL;
    uintptr_t end         = 0ULL;
    size_t    count       = 0u;
    uint64_t  fingerprint = 0ULL;
};

bool ComputeDbSliceInfoUnchecked(uintptr_t selfAddr, DbSliceInfo& outInfo) noexcept {
    outInfo = DbSliceInfo{};
    const uintptr_t dbBeg = *reinterpret_cast<const uintptr_t*>(selfAddr + kOffShaderSysDbsBegin);
    const uintptr_t dbEnd = *reinterpret_cast<const uintptr_t*>(selfAddr + kOffShaderSysDbsEnd);
    if (dbEnd < dbBeg) {
        return false;
    }
    const uintptr_t span = dbEnd - dbBeg;
    if ((span % sizeof(uintptr_t)) != 0u) {
        return false;
    }
    const size_t count = span / sizeof(uintptr_t);
    if (count > kMaxShaderDatabases) {
        return false;
    }
    if (count > 0u && !ru::seh::IsPlausibleUserPtr(dbBeg)) {
        return false;
    }

    uint64_t hash = 0xCBF29CE484222325ULL;
    hash ^= static_cast<uint64_t>(count);
    hash *= 0x100000001B3ULL;
    const auto* dbs = reinterpret_cast<const uintptr_t*>(dbBeg);
    for (size_t i = 0u; i < count; ++i) {
        hash ^= static_cast<uint64_t>(dbs[i]);
        hash *= 0x100000001B3ULL;
    }

    outInfo.begin       = dbBeg;
    outInfo.end         = dbEnd;
    outInfo.count       = count;
    outInfo.fingerprint = hash;
    return true;
}

bool RebuildDatabaseSamplersUnderLockSeh(
    uintptr_t        selfAddr,
    bool             rebuildAll,
    const uintptr_t* knownDbs,
    size_t           knownDbCount,
    uintptr_t*       outLiveDbs,
    size_t&          outLiveCount,
    size_t&          outRebuiltCount,
    uint64_t&        outPostFingerprint) noexcept {
    outLiveCount       = 0u;
    outRebuiltCount    = 0u;
    outPostFingerprint = 0ULL;
    void* const mutex = reinterpret_cast<void*>(selfAddr + kOffShaderSysMutex);
    const auto fnLock = reinterpret_cast<FnMutexOp>(kAddrMutexLock);
    const auto fnUnlock = reinterpret_cast<FnMutexOp>(kAddrMutexUnlock);
    const auto fnRebuild = reinterpret_cast<FnRebuildSamplers>(kAddrRebuildSamplers);

    bool ok = false;
    bool locked = false;
    __try {
        fnLock(mutex);
        locked = true;
        __try {
            DbSliceInfo slice{};
            if (ComputeDbSliceInfoUnchecked(selfAddr, slice)) {
                const auto* dbs = reinterpret_cast<const uintptr_t*>(slice.begin);
                outLiveCount       = slice.count;
                outPostFingerprint = slice.fingerprint;
                for (size_t i = 0u; i < slice.count; ++i) {
                    const uintptr_t db = dbs[i];
                    outLiveDbs[i] = db;
                    if (!ru::seh::IsPlausibleUserPtr(db)) {
                        continue;
                    }
                    bool needDbRebuild = rebuildAll;
                    if (!needDbRebuild) {
                        bool found = false;
                        for (size_t j = 0u; j < knownDbCount; ++j) {
                            if (knownDbs[j] == db) {
                                found = true;
                                break;
                            }
                        }
                        needDbRebuild = !found;
                    }
                    if (needDbRebuild) {
                        fnRebuild(reinterpret_cast<void*>(db));
                        ++outRebuiltCount;
                    }
                }
                ok = true;
            }
        } __finally {
            if (locked) {
                locked = false;
                fnUnlock(mutex);
            }
        }
    } __except (ru::seh::RecordFaultFilter(g_beginFrameFault, GetExceptionCode())) {
        if (locked) {
            locked = false;
            fnUnlock(mutex);
        }
        ok = false;
    }
    return ok;
}

bool ReadBeginFrameBiasStateSeh(
    uintptr_t    selfAddr,
    uintptr_t&   outSettingsAddr,
    float&       outCurSettingsBias,
    DbSliceInfo& outSlice) noexcept {
    outSettingsAddr    = 0ULL;
    outCurSettingsBias = 0.0f;
    outSlice           = DbSliceInfo{};
    if (!ru::seh::IsPlausibleUserPtr(selfAddr)) {
        return false;
    }
    __try {
        const uintptr_t settingsAddr = *reinterpret_cast<const uintptr_t*>(selfAddr + kOffShaderSysSettings);
        if (!ru::seh::IsPlausibleUserPtr(settingsAddr)) {
            return false;
        }
        const float curBias = *reinterpret_cast<const float*>(settingsAddr + kOffSettingsMipmapBias);
        DbSliceInfo slice{};
        if (!ComputeDbSliceInfoUnchecked(selfAddr, slice)) {
            return false;
        }
        outSettingsAddr    = settingsAddr;
        outCurSettingsBias = curBias;
        outSlice           = slice;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_beginFrameFault, GetExceptionCode())) {
        return false;
    }
}

bool WriteSettingsMipBiasSeh(uintptr_t settingsAddr, float bias) noexcept {
    __try {
        *reinterpret_cast<float*>(settingsAddr + kOffSettingsMipmapBias) = bias;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_beginFrameFault, GetExceptionCode())) {
        return false;
    }
}

void SyncPrebakedSamplers(uintptr_t selfAddr, float appliedBias) noexcept {
    if (!std::isfinite(appliedBias)) {
        return;
    }

    uintptr_t settingsAddr = 0ULL;
    float curSettingsBias = 0.0f;
    DbSliceInfo slice{};
    if (!ReadBeginFrameBiasStateSeh(selfAddr, settingsAddr, curSettingsBias, slice)) {
        return;
    }

    uintptr_t knownDbs[kMaxShaderDatabases]{};
    size_t knownDbCount = 0u;
    AcquireSRWLockShared(&g_samplerSyncLock);
    const bool     hasBaked = g_hasBakedBias;
    const float    lastBias = g_lastBakedBias;
    const uint64_t lastFp   = g_lastDbFingerprint;
    if (hasBaked && g_syncedDbs->size() <= kMaxShaderDatabases) {
        knownDbCount = g_syncedDbs->size();
        for (size_t i = 0u; i < knownDbCount; ++i) {
            knownDbs[i] = (*g_syncedDbs)[i];
        }
    }
    ReleaseSRWLockShared(&g_samplerSyncLock);

    const bool biasChanged =
        (!hasBaked && appliedBias != 0.0f) ||
        (std::fabs(appliedBias - lastBias) > 1e-5f) ||
        (std::fabs(curSettingsBias - appliedBias) > 1e-5f);
    const bool dbListChanged = (slice.fingerprint != lastFp);

    if (!biasChanged && !dbListChanged) {
        return;
    }

    if (!biasChanged && appliedBias == 0.0f) {
        AcquireSRWLockExclusive(&g_samplerSyncLock);
        g_hasBakedBias      = true;
        g_lastBakedBias     = appliedBias;
        g_lastDbFingerprint = slice.fingerprint;
        g_syncedDbs->clear();
        ReleaseSRWLockExclusive(&g_samplerSyncLock);
        return;
    }

    if (biasChanged || std::fabs(curSettingsBias - appliedBias) > 1e-5f) {
        if (!WriteSettingsMipBiasSeh(settingsAddr, appliedBias)) {
            return;
        }
    }

    uintptr_t liveDbs[kMaxShaderDatabases]{};
    size_t liveCount = 0u;
    size_t rebuiltCount = 0u;
    uint64_t postFingerprint = 0ULL;
    if (RebuildDatabaseSamplersUnderLockSeh(
            selfAddr,
            biasChanged,
            knownDbs,
            knownDbCount,
            liveDbs,
            liveCount,
            rebuiltCount,
            postFingerprint)) {
        AcquireSRWLockExclusive(&g_samplerSyncLock);
        g_hasBakedBias      = true;
        g_lastBakedBias     = appliedBias;
        g_lastDbFingerprint = postFingerprint;
        g_syncedDbs->assign(liveDbs, liveDbs + liveCount);
        ReleaseSRWLockExclusive(&g_samplerSyncLock);

        if (rebuiltCount > 0u && !g_loggedFirstRebuild.exchange(true, std::memory_order_acq_rel)) {
            log::Info(
                "SamplerBiasFix: rebuilt pre-baked samplers once per change (bias=%.3f, dbs=%zu/%zu).",
                static_cast<double>(appliedBias),
                rebuiltCount,
                liveCount);
        }
    }
}

uint64_t __fastcall Hooked_DxShaderSystemBeginFrame(void* self) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    const uint64_t ret = g_beginFrameHook->call<uint64_t>(self);
    if (self != nullptr) {
        SyncPrebakedSamplers(reinterpret_cast<uintptr_t>(self), GetAppliedMipmapBias());
    }
    return ret;
}

// Matches sub_140601B30 (0x140601C3C..0x140601C87) and FUN_14060b200 (0x14060B36C..0x14060B3A4).
bool FixSamplerDescSeh(
    uintptr_t shaderCtxAddr,
    uintptr_t reflEntryAddr,
    uintptr_t rbpAddr,
    SamplerFixResult& outRes) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(shaderCtxAddr) ||
        !ru::seh::IsPlausibleUserPtr(reflEntryAddr) ||
        rbpAddr < 0x58ULL ||
        !ru::seh::IsPlausibleUserPtr(rbpAddr - 0x58ULL)) {
        return false;
    }

    __try {
        const uintptr_t settingsAddr =
            *reinterpret_cast<const uintptr_t*>(shaderCtxAddr + kOffDxShaderContextSettings);
        if (!ru::seh::IsPlausibleUserPtr(settingsAddr)) {
            return false;
        }

        const uint32_t rawTier =
            *reinterpret_cast<const uint32_t*>(reflEntryAddr + kOffReflectionSamplerTier);
        const int32_t forceMaxAniso =
            *reinterpret_cast<const int32_t*>(settingsAddr + kOffSettingsForceMaxAnisotropy);

        uint32_t translated = rawTier;
        if (forceMaxAniso != -1) {
            translated = static_cast<uint32_t>(forceMaxAniso);
        } else {
            switch (rawTier) {
            case 4u:
                translated = 1u;
                break;
            case 0u:
                translated = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffSettingsMaxAnisotropyLow);
                break;
            case 1u:
                translated = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffSettingsMaxAnisotropyMedium);
                break;
            case 2u:
                translated = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffSettingsMaxAnisotropyHigh);
                break;
            case 3u:
                translated = *reinterpret_cast<const uint32_t*>(settingsAddr + kOffSettingsMaxAnisotropyUltra);
                break;
            default:
                break;
            }
        }
        translated = (std::clamp)(translated, kMinAnisotropy, kMaxAnisotropy);

        auto* const descMaxAniso = reinterpret_cast<uint32_t*>(rbpAddr - kStackOffMaxAnisotropy);
        *descMaxAniso = translated;

        auto* const descMipBias = reinterpret_cast<float*>(rbpAddr - kStackOffMipLodBias);
        const float oldBias     = *descMipBias;
        float       newBias     = oldBias;

        const float rawSettingsMipBias =
            *reinterpret_cast<const float*>(settingsAddr + kOffSettingsMipmapBias);
        const float appliedMipBias = GetAppliedMipmapBias();
        const float settingsMipBias =
            (std::isfinite(appliedMipBias) && appliedMipBias != 0.0f)
                ? appliedMipBias
                : rawSettingsMipBias;
        if (std::isfinite(settingsMipBias) && settingsMipBias != 0.0f) {
            float viewBias = oldBias;
            const uintptr_t viewAddr =
                *reinterpret_cast<const uintptr_t*>(shaderCtxAddr + kOffDxShaderContextView);
            if (ru::seh::IsPlausibleUserPtr(viewAddr)) {
                const float rawViewBias =
                    *reinterpret_cast<const float*>(viewAddr + kOffDispatchViewMipBias);
                if (std::isfinite(rawViewBias)) {
                    viewBias = rawViewBias;
                }
            }
            if (std::isfinite(viewBias)) {
                newBias = (std::clamp)(viewBias + settingsMipBias, kMinMipLodBias, kMaxMipLodBias);
                *descMipBias = newBias;
            }
        }

        outRes.rawTier       = rawTier;
        outRes.maxAnisotropy = translated;
        outRes.oldMipBias    = oldBias;
        outRes.newMipBias    = newBias;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_fixSamplerDescFault, GetExceptionCode())) {
        return false;
    }
}

void OnBindSamplersRebuildDesc(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    SamplerFixResult res{};
    if (!FixSamplerDescSeh(ctx.rbx, ctx.rdi, ctx.rbp, res)) {
        return;
    }

    if ((res.maxAnisotropy != res.rawTier || std::fabs(res.newMipBias - res.oldMipBias) > 1e-4f) &&
        !g_loggedFirstFix.exchange(true, std::memory_order_acq_rel)) {
        log::Info(
            "SamplerBiasFix: translated per-view sampler rebuild (rawTier=%u -> MaxAnisotropy=%u, MipLODBias=%.3f -> %.3f).",
            res.rawTier,
            res.maxAnisotropy,
            static_cast<double>(res.oldMipBias),
            static_cast<double>(res.newMipBias));
    }
}

} // namespace

void InstallSamplerBiasFix() {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!mem::IsMainExecutableRivalsX64()) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    static constexpr uint8_t kSigBeginFrame[19] = {
        0x40, 0x53,                                     // push    rbx
        0x48, 0x83, 0xEC, 0x20,                         // sub     rsp, 0x20
        0x48, 0x8B, 0x01,                               // mov     rax, qword ptr [rcx]
        0x48, 0x8B, 0xD9,                               // mov     rbx, rcx
        0xC6, 0x81, 0x9A, 0x00, 0x00, 0x00, 0x01,       // mov     byte ptr [rcx + 0x9A], 1
    };
    static constexpr uint8_t kSigRebuildSamplers[12] = {
        0x4C, 0x8B, 0xDC,                               // mov     r11, rsp
        0x41, 0x55,                                     // push    r13
        0x48, 0x81, 0xEC, 0xB0, 0x00, 0x00, 0x00,       // sub     rsp, 0xB0
    };
    static constexpr uint8_t kSigHookSite[18] = {
        0x48, 0x8B, 0x05, 0xE0, 0x87, 0x73, 0x01,       // mov     rax, qword ptr [rip + 0x17387e0]
        0x48, 0x8D, 0x8B, 0x38, 0x09, 0x00, 0x00,       // lea     rcx, [rbx + 0x938]
        0x4C, 0x8D, 0x45, 0xA8,                         // lea     r8,  [rbp - 0x58]
    };

    if (!ru::hooks::VerifyPrologueBytes(
            kAddrRebuildSamplers,
            kSigRebuildSamplers,
            sizeof(kSigRebuildSamplers),
            "DxShaderDatabase::rebuildSamplers") ||
        !ru::hooks::VerifyFunctionPdataContaining(
            kAddrBindSamplersHook,
            kAddrBindSamplersLoopStart,
            kAddrBindSamplersLoopEnd,
            "DxShaderContext::bindSamplersAndStaticTextures",
            true)) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeHookCalls, 200);
    if (!tx.AddInlineVerified(
            g_beginFrameHook,
            kAddrBeginFrame,
            kAddrBeginFrameEnd,
            kSigBeginFrame,
            sizeof(kSigBeginFrame),
            reinterpret_cast<void*>(&Hooked_DxShaderSystemBeginFrame),
            "SamplerBiasFix::BeginFrame",
            true) ||
        !tx.AddMidVerified(
            g_bindSamplersHook,
            kAddrBindSamplersHook,
            kSigHookSite,
            sizeof(kSigHookSite),
            &OnBindSamplersRebuildDesc,
            "SamplerBiasFix::BindSamplersRebuildDesc")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }
    tx.Commit();

    log::Info(
        "SamplerBiasFix: armed beginFrame sampler sync @ 0x%llX and rebuild desc mid-hook @ 0x%llX.",
        static_cast<unsigned long long>(kAddrBeginFrame),
        static_cast<unsigned long long>(kAddrBindSamplersHook));
}

} // namespace ru::display
