// SPDX-License-Identifier: MIT
#include "display/Dx11RhiOpt.h"

#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <atomic>
#include <cstdint>

namespace ru::display {
namespace {

// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);

// Dx11RenderDevice::beginFrameAndWaitGpuFence (spin-loop .pdata chunk 0x1405E53A1..0x1405E5460):
//   0x1405E53EB: initial ID3D11DeviceContext::GetData(pAsync, &done, 4, 0) (flushes once; kept intact)
//   0x1405E543A: 89 6C 24 20        mov dword ptr [rsp+0x20], ebp   ; bug: Flags=0 flushes every spin iteration
//   0x1405E543E: FF 90 E8 00 00 00  call qword ptr [rax+0xE8]       ; ID3D11DeviceContext::GetData
//   0x1405E5444: 83 F8 01           cmp eax, 1                      ; S_FALSE
constexpr uintptr_t kAddrGpuFenceSpinChunkBeg    = 0x1405E53A1ULL;
constexpr uintptr_t kAddrGpuFenceSpinChunkEnd    = 0x1405E5460ULL;
constexpr uintptr_t kAddrGpuFenceSpinGetDataCall = 0x1405E543EULL;

constexpr uint8_t kSigGpuFenceSpinGetDataCall[9] = {
    0xFF, 0x90, 0xE8, 0x00, 0x00, 0x00, // call qword ptr [rax+0xE8]
    0x83, 0xF8, 0x01,                   // cmp eax, 1
};

constexpr uint32_t kD3d11AsyncGetDataDoNotFlush = 1u;

ru::NoDestruct<SafetyHookMid> g_gpuFenceSpinHook{};
std::atomic<uint32_t>         g_activeRhiOptCalls{0u};
std::atomic<bool>             g_installed{false};

void OnGpuFenceSpinGetDataMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x20ULL, kD3d11AsyncGetDataDoNotFlush);
}

} // namespace

void InstallDx11RhiOpt() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (!ru::hooks::VerifyFunctionPdataContaining(
            kAddrGpuFenceSpinGetDataCall,
            kAddrGpuFenceSpinChunkBeg,
            kAddrGpuFenceSpinChunkEnd,
            "Dx11RhiOpt::beginFrameAndWaitGpuFence",
            true)) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    ru::hooks::HookTransaction tx;
    tx.SetDrainCounter(&g_activeRhiOptCalls);
    if (!tx.AddMidVerified(
            g_gpuFenceSpinHook,
            kAddrGpuFenceSpinGetDataCall,
            kSigGpuFenceSpinGetDataCall,
            sizeof(kSigGpuFenceSpinGetDataCall),
            &OnGpuFenceSpinGetDataMid,
            "Dx11RhiOpt::beginFrameAndWaitGpuFence")) {
        g_installed.store(false, std::memory_order_release);
        return;
    }

    tx.Commit();
    ru::log::Info("Dx11RhiOpt: beginFrameAndWaitGpuFence DONOTFLUSH armed @ 0x%llX",
                  static_cast<unsigned long long>(kAddrGpuFenceSpinGetDataCall));
}

void ShutdownDx11RhiOpt() noexcept {
    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    g_gpuFenceSpinHook->reset();
    (void)ru::hooks::DrainActiveCalls(g_activeRhiOptCalls);
}

} // namespace ru::display
