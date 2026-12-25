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

namespace ru::display {
namespace {

// Verified NFS14.exe v1.4.0.0 x64 (ImageBase = 0x140000000, ASLR off):
//   DxShaderContext::bindSamplersAndStaticTextures (entry 0x1405FEA80, loop .pdata 0x1405FEB73..0x1405FEDCE):
//     0x1405FEC0A: ucomiss xmm8, dword ptr [rax + 0x38]  ; per-view MipLODBias != 0.0f
//     0x1405FEC0F: je      0x1405FECCC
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
constexpr uintptr_t kAddrBindSamplersLoopStart     = 0x1405FEB73ULL;
constexpr uintptr_t kAddrBindSamplersLoopEnd       = 0x1405FEDCEULL;
constexpr uintptr_t kAddrBindSamplersBiasCheck     = 0x1405FEC0AULL;
constexpr uintptr_t kAddrBindSamplersRebuildStart  = 0x1405FEC15ULL;
constexpr uintptr_t kAddrBindSamplersHook          = 0x1405FECA9ULL;
constexpr uintptr_t kAddrBindSamplersSkipRebuild   = 0x1405FECCCULL;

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
constexpr float    kMinMipLodBias                  = -16.0f;
constexpr float    kMaxMipLodBias                  = 15.99f; // 0x417FD70A in 0x1405FED18

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_biasCheckHook{};
ru::NoDestruct<SafetyHookMid> g_bindSamplersHook{};
std::atomic<bool>             g_installed{false};
std::atomic<uint32_t>         g_activeHookCalls{0};
std::atomic<bool>             g_loggedFirstFix{false};
std::atomic<float>            g_lastSyncedJitterMipBias{0.0f};

ru::seh::FaultSite g_biasCheckFault{"SamplerBiasFix::BiasCheck"};
ru::seh::FaultSite g_fixSamplerDescFault{"SamplerBiasFix::FixSamplerDesc"};

struct SamplerFixResult {
    uint32_t rawTier       = 0u;
    uint32_t maxAnisotropy = 1u;
    float    oldMipBias    = 0.0f;
    float    newMipBias    = 0.0f;
};

bool ShouldRebuildSamplerSeh(
    uintptr_t shaderCtxAddr,
    uintptr_t viewParamsAddr,
    float appliedMipBias,
    bool& outRebuild) noexcept {
    outRebuild = false;
    if (!ru::seh::IsPlausibleUserPtr(shaderCtxAddr) ||
        !ru::seh::IsPlausibleUserPtr(viewParamsAddr)) {
        return false;
    }

    __try {
        const float viewMipBias =
            *reinterpret_cast<const float*>(viewParamsAddr + kOffDispatchViewMipBias);

        float rawSettingsMipBias = 0.0f;
        const uintptr_t settingsAddr =
            *reinterpret_cast<const uintptr_t*>(shaderCtxAddr + kOffDxShaderContextSettings);
        if (ru::seh::IsPlausibleUserPtr(settingsAddr)) {
            rawSettingsMipBias =
                *reinterpret_cast<const float*>(settingsAddr + kOffSettingsMipmapBias);

            const float lastSynced = g_lastSyncedJitterMipBias.load(std::memory_order_relaxed);
            if (std::isfinite(appliedMipBias) &&
                (appliedMipBias != lastSynced ||
                 (appliedMipBias != 0.0f && rawSettingsMipBias != appliedMipBias))) {
                *reinterpret_cast<float*>(settingsAddr + kOffSettingsMipmapBias) = appliedMipBias;
                rawSettingsMipBias = appliedMipBias;
                g_lastSyncedJitterMipBias.store(appliedMipBias, std::memory_order_relaxed);
            }
        }

        const bool hasViewBias     = std::isfinite(viewMipBias) && viewMipBias != 0.0f;
        const bool hasSettingsBias = std::isfinite(rawSettingsMipBias) && rawSettingsMipBias != 0.0f;
        const bool hasAppliedBias  = std::isfinite(appliedMipBias) && appliedMipBias != 0.0f;
        outRebuild = hasViewBias || hasSettingsBias || hasAppliedBias;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_biasCheckFault, GetExceptionCode())) {
        return false;
    }
}

void OnBindSamplersBiasCheck(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeHookCalls);

    const float appliedMipBias = GetAppliedMipmapBias();
    bool rebuild = false;
    if (!ShouldRebuildSamplerSeh(ctx.rbx, ctx.rax, appliedMipBias, rebuild)) {
        ctx.rip = kAddrBindSamplersSkipRebuild;
        return;
    }

    ctx.rip = rebuild ? kAddrBindSamplersRebuildStart : kAddrBindSamplersSkipRebuild;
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

    static constexpr uint8_t kSigBiasCheck[11] = {
        0x44, 0x0F, 0x2E, 0x40, 0x38,             // ucomiss xmm8, dword ptr [rax + 0x38]
        0x0F, 0x84, 0xB7, 0x00, 0x00, 0x00,       // je      0x1405feccc
    };
    static constexpr uint8_t kSigHookSite[18] = {
        0x48, 0x8B, 0x05, 0xE0, 0x87, 0x73, 0x01, // mov     rax, qword ptr [rip + 0x17387e0]
        0x48, 0x8D, 0x8B, 0x38, 0x09, 0x00, 0x00, // lea     rcx, [rbx + 0x938]
        0x4C, 0x8D, 0x45, 0xA8,                   // lea     r8,  [rbp - 0x58]
    };

    if (!ru::hooks::VerifyFunctionPdataContaining(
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
    if (!tx.AddMidVerified(
            g_biasCheckHook,
            kAddrBindSamplersBiasCheck,
            kSigBiasCheck,
            sizeof(kSigBiasCheck),
            &OnBindSamplersBiasCheck,
            "SamplerBiasFix::BiasCheck") ||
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
        "SamplerBiasFix: armed per-view sampler AF/MipmapBias mid-hooks @ 0x%llX, 0x%llX.",
        static_cast<unsigned long long>(kAddrBindSamplersBiasCheck),
        static_cast<unsigned long long>(kAddrBindSamplersHook));
}

} // namespace ru::display
