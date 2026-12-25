// SPDX-License-Identifier: MIT
#include "display/Dx11RhiOpt.h"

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

namespace ru::display {
namespace {

// SafetyHookMid pushes the trampoline address before `push rsp`, so ctx.rsp == orig_rsp - 8.
constexpr uintptr_t kSafetyHookMidRspShift = sizeof(uintptr_t);

// 1. Dx11RenderDevice::beginFrameAndWaitGpuFence (spin-loop .pdata chunk 0x1405E53A1..0x1405E5460):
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

// 2. DX11.1 CB offsetting & WRITE_NO_OVERWRITE instancing restoration:
//   - Dx11RenderDevice::createDevice (.pdata 0x1405E99C0..0x1405EA699):
//       0x1405EA2E7: 41 C6 86 E8 00 00 00 00  mov byte ptr [r14+0xE8], 0
//     Unconditional kill-switch placed after the QI(ID3D11Device1/DeviceContext1) check;
//     the safe else-branch fallback at 0x1405EA2DF stays intact when NOPing only 0x1405EA2E7.
//   - DxConstantBufferPool::releaseMapping (.pdata 0x1405ED440..0x1405ED4CF):
//       0x1405ED464: 74 63 -> 74 50 (je 0x1405ED4B6 unlock instead of 0x1405ED4C9 mutex leak)
//       0x1405ED48D: 48 83 C4 20 5B C3 -> EB 27 90 90 90 90 (jmp 0x1405ED4B6 unlock)
//   - DxConstantBufferPool::ctor (.pdata 0x1405E1860..0x1405E1A47):
//       Leaves m_frameIndex (+0x28) uninitialized on heap allocation.
constexpr uintptr_t kAddrCreateDeviceBegin       = 0x1405E99C0ULL;
constexpr uintptr_t kAddrCreateDeviceEnd         = 0x1405EA699ULL;
constexpr uintptr_t kAddrDx11Dot1KillSwitch      = 0x1405EA2E7ULL;

constexpr uintptr_t kAddrCbPoolReleaseMapBegin   = 0x1405ED440ULL;
constexpr uintptr_t kAddrCbPoolReleaseMapEnd     = 0x1405ED4CFULL;
constexpr uintptr_t kAddrCbPoolLeakEmptyBranch   = 0x1405ED464ULL;
constexpr uintptr_t kAddrCbPoolLeakNotFoundRet   = 0x1405ED48DULL;

constexpr uintptr_t kAddrCbPoolCtorBegin         = 0x1405E1860ULL;
constexpr uintptr_t kAddrCbPoolCtorEnd           = 0x1405E1A47ULL;

constexpr uint8_t kExpectedDx11Dot1KillSwitch[8] = {
    0x41, 0xC6, 0x86, 0xE8, 0x00, 0x00, 0x00, 0x00, // mov byte ptr [r14+0xE8], 0
};
constexpr uint8_t kNop8[8] = {
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
};

constexpr uint8_t kExpectedCbPoolLeakEmpty[2]  = {0x74, 0x63}; // je 0x1405ED4C9
constexpr uint8_t kPatchedCbPoolLeakEmpty[2]   = {0x74, 0x50}; // je 0x1405ED4B6

constexpr uint8_t kExpectedCbPoolLeakReturn[6] = {0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3}; // add rsp,0x20; pop rbx; ret
constexpr uint8_t kPatchedCbPoolLeakReturn[6]  = {0xEB, 0x27, 0x90, 0x90, 0x90, 0x90}; // jmp 0x1405ED4B6; nop4

constexpr uint8_t kSigCbPoolCtor[16] = {
    0x48, 0x89, 0x4C, 0x24, 0x08, // mov [rsp+8], rcx
    0x55, 0x53, 0x56, 0x57,       // push rbp, rbx, rsi, rdi
    0x41, 0x56,                   // push r14
    0x48, 0x8B, 0xEC,             // mov rbp, rsp
    0x48, 0x83,                   // sub rsp, 0x60
};

//   - WorldRenderer::buildDrawPasses (.pdata 0x1406ED890..0x1406F11C6):
//       0x1406F0FEB calls ShaderSystem::dispatch(&JStack_310, ...), which under DX11.1 schedules
//       (workerCount + 1) async DxShaderSystem::shaderProcessJob (0x140608510) jobs. Each worker
//       immediately enters DxConstantBufferPool::allocate -> Dx11RenderDevice::acquireThreadOwnership.
//       0x1406F101C..0x1406F1038 then waits on pending cull jobs (qStack_388) via waitForJob BEFORE
//       releasing thread ownership at 0x1406F108F, causing an AB-BA worker-exhaustion deadlock if any
//       cull job still needs a worker thread. Releasing thread ownership across 0x1406F101C..0x1406F1039
//       eliminates the deadlock and lets shaderProcessJob run concurrently with cull waits.
constexpr uintptr_t kGlobalDx11RenderDevicePtr       = 0x141D37498ULL;
constexpr uintptr_t kAddrJobManagerWaitForJob        = 0x140134500ULL;
constexpr uintptr_t kAddrBuildDrawPassesBegin        = 0x1406ED890ULL;
constexpr uintptr_t kAddrBuildDrawPassesEnd          = 0x1406F11C6ULL;
constexpr uintptr_t kAddrBuildDrawPassesWaitJobs     = 0x1406F101CULL;
constexpr uintptr_t kAddrBuildDrawPassesWaitJobsDone = 0x1406F1039ULL;
constexpr uintptr_t kJobHandleStrideBytes            = 0x18ULL;

constexpr uint8_t kSigBuildDrawPassesWaitJobs[16] = {
    0x49, 0x8B, 0xDC,             // mov rbx, r12
    0x8B, 0xFA,                   // mov edi, edx
    0x49, 0x8D, 0x0C, 0x18,       // lea rcx, [r8+rbx]
    0xE8, 0xD6, 0x34, 0xA4, 0xFF, // call 0x140134500 (fb::JobManager::waitForJob)
    0x48, 0x8D,                   // lea rbx, [rbx+0x18]
};

// 3. Dx11RenderContext::clear (.pdata 0x1405E71F0..0x1405E73BD):
//   0x1405E722E..0x1405E730A constructs a stack fb::StringBuilder at [rsp+0x40], calls
//   getName()/getColorTargetCount() in a loop to format "clear \"<name>\" C0|...", and
//   never passes the string anywhere (dead debug marker). Inside that dead block,
//   0x1405E727D zeroes ebp, which remains live at 0x1405E7310 and 0x1405E735E..0x1405E736A.
//   We zero ebp, zero [rsp+0x40] (so ~StringBuilder @ 0x14013B500 sees bit 0 == 0 and is a
//   no-op if C++ EH ever unwinds or during live patch/unpatch transitions), jump to 0x1405E730B,
//   and NOP the epilogue ~StringBuilder call at 0x1405E738C.
constexpr uintptr_t kAddrRenderCtxClearBegin     = 0x1405E71F0ULL;
constexpr uintptr_t kAddrRenderCtxClearEnd       = 0x1405E73BDULL;
constexpr uintptr_t kAddrRenderCtxClearSbStart   = 0x1405E722EULL;
constexpr uintptr_t kAddrRenderCtxClearSbDtor    = 0x1405E738CULL;

constexpr uint8_t kExpectedClearSbStart[16] = {
    0x41, 0xB8, 0x80, 0x00, 0x00, 0x00, // mov r8d, 0x80
    0x48, 0x8D, 0x54, 0x24, 0x58,       // lea rdx, [rsp+0x58]
    0x48, 0x8D, 0x4C, 0x24, 0x40,       // lea rcx, [rsp+0x40]
};
constexpr uint8_t kPatchedClearSbStart[16] = {
    0x31, 0xED,                         // xor ebp, ebp
    0x48, 0x89, 0x6C, 0x24, 0x40,       // mov qword ptr [rsp+0x40], rbp
    0xE9, 0xD1, 0x00, 0x00, 0x00,       // jmp 0x1405E730B
    0x0F, 0x1F, 0x40, 0x00,             // nop dword ptr [rax]
};

constexpr uint8_t kExpectedClearSbDtor[10] = {
    0x48, 0x8D, 0x4C, 0x24, 0x40,       // lea rcx, [rsp+0x40]
    0xE8, 0x6A, 0x41, 0xB5, 0xFF,       // call 0x14013B500 (~StringBuilder)
};
constexpr uint8_t kPatchedClearSbDtor[10] = {
    0x0F, 0x1F, 0x44, 0x00, 0x00,       // nop dword ptr [rax+rax]
    0x0F, 0x1F, 0x44, 0x00, 0x00,       // nop dword ptr [rax+rax]
};

// 4. DX11 state cache +1 COM refcount leaks:
//   On cache miss, each of the 4 DxStateCache::get*State methods and Dx11RenderContext::setSamplerState
//   creates a fresh ID3D11*State via ID3D11Device::Create*State (refcount = 1), stores it in the cache
//   slot (which only releases once on eviction/teardown), and then calls IUnknown::AddRef() a second
//   time (refcount = 2). Cache hits return a raw borrowed pointer without AddRef, so callers never
//   Release() the returned state object; the extra AddRef permanently leaks every created state object.
struct StateCacheLeakSite {
    const char* label;
    uintptr_t   funcBegin;
    uintptr_t   funcEnd;
    uintptr_t   addRefSeqAddr;
};

constexpr StateCacheLeakSite kStateCacheLeakSites[5] = {
    {"Dx11RhiOpt::getBlendStateLeak",        0x1405EE680ULL, 0x1405EE767ULL, 0x1405EE72AULL},
    {"Dx11RhiOpt::getDepthStencilStateLeak", 0x1405EE880ULL, 0x1405EE957ULL, 0x1405EE91DULL},
    {"Dx11RhiOpt::getRasterizerStateLeak",   0x1405EF780ULL, 0x1405EF85BULL, 0x1405EF821ULL},
    {"Dx11RhiOpt::getSamplerStateLeak",      0x1405EF890ULL, 0x1405EF96EULL, 0x1405EF934ULL},
    {"Dx11RhiOpt::setSamplerStateLeak",      0x1405F6A70ULL, 0x1405F6CF8ULL, 0x1405F6BAFULL},
};

constexpr uint8_t kExpectedExtraAddRef9[9] = {
    0x48, 0x8B, 0x03, // mov rax, qword ptr [rbx]
    0x48, 0x8B, 0xCB, // mov rcx, rbx
    0xFF, 0x50, 0x08, // call qword ptr [rax+8]  ; IUnknown::AddRef
};
constexpr uint8_t kNop9[9] = {
    0x0F, 0x1F, 0x44, 0x00, 0x00, // nop dword ptr [rax+rax]
    0x0F, 0x1F, 0x40, 0x00,       // nop dword ptr [rax]
};

ru::NoDestruct<SafetyHookMid>    g_gpuFenceSpinHook{};
ru::NoDestruct<SafetyHookInline> g_cbPoolCtorHook{};
ru::NoDestruct<SafetyHookMid>    g_buildDrawPassesWaitHook{};
ru::NoDestruct<SafetyHookMid>    g_uavDescResetHook{};
ru::NoDestruct<SafetyHookMid>    g_uavDescPassHook{};
ru::NoDestruct<SafetyHookMid>    g_swapChainNullGuardHook{};
ru::NoDestruct<SafetyHookInline> g_wndMsgNullScreenHook{};
ru::NoDestruct<SafetyHookMid>    g_dxAsyncWorkerNotifyHook{};
ru::NoDestruct<SafetyHookMid>    g_dxAsyncFlushNotifyHook{};
ru::NoDestruct<SafetyHookMid>    g_dxAsyncWaitSpinHook{};
ru::NoDestruct<SafetyHookMid>    g_dxAsyncDtorDrainHook{};
ru::NoDestruct<SafetyHookMid>    g_dxAsyncCtorPrioHook{};
ru::NoDestruct<SafetyHookMid>    g_dxAsyncEnqueueHook{};

SRWLOCK               g_dxAsyncDoneLock = SRWLOCK_INIT;
CONDITION_VARIABLE    g_dxAsyncDoneCv   = CONDITION_VARIABLE_INIT;
std::atomic<uint32_t> g_dxAsyncInFlightCount{0u};
std::atomic<bool>     g_dxAsyncWorkerPrioBoosted{false};

// 7. DxAsyncResourceManager wait ordering, sleep-spin, and destructor drain fixes:
//   - waitForRequest polls m_completedCount (+0x54) against req->id (+0xF0) using Thread::sleep(1).
//     Because enqueueCreate assigns m_nextRequestId outside m_queueMutex, out-of-order insertion
//     or 32-bit wraparound can wake waiters early; wait on per-request m_done (+0xF4) with a
//     condition variable woken by workerThreadEntry and flushOnePendingRequest instead.
//   - ~DxAsyncResourceManager calls flushOnePendingRequest only once after stopping the worker;
//     drain remaining queued requests before list teardown.
constexpr uintptr_t kAddrDxAsyncWaitBegin      = 0x1405EC7A0ULL;
constexpr uintptr_t kAddrDxAsyncWaitEnd        = 0x1405EC8F5ULL;
constexpr uintptr_t kAddrDxAsyncWaitSpin       = 0x1405EC7C2ULL;
constexpr uintptr_t kAddrDxAsyncWaitDone       = 0x1405EC7E5ULL;
constexpr uint8_t   kSigDxAsyncWaitSpin[11]    = {
    0x8B, 0x41, 0x54,             // mov eax, dword ptr [rcx+0x54]
    0x3B, 0x82, 0xF0, 0x00, 0x00, 0x00, // cmp eax, dword ptr [rdx+0xF0]
    0x73, 0x18,                   // jae 0x1405EC7E5
};

constexpr uintptr_t kAddrDxAsyncWorkerBegin    = 0x1405F7411ULL;
constexpr uintptr_t kAddrDxAsyncWorkerEnd      = 0x1405F75D3ULL;
constexpr uintptr_t kAddrDxAsyncWorkerNotify   = 0x1405F7573ULL;
constexpr uint8_t   kSigDxAsyncWorkerNotify[14] = {
    0x8B, 0x83, 0xF0, 0x00, 0x00, 0x00, // mov eax, dword ptr [rbx+0xF0]
    0x49, 0x8D, 0x4E, 0x20,       // lea rcx, [r14+0x20]
    0x41, 0x89, 0x46, 0x54,       // mov dword ptr [r14+0x54], eax
};

constexpr uintptr_t kAddrDxAsyncFlushOne       = 0x1405F8130ULL;
constexpr uintptr_t kAddrDxAsyncFlushEnd       = 0x1405F8263ULL;
constexpr uintptr_t kAddrDxAsyncFlushNotify    = 0x1405F823AULL;
constexpr uint8_t   kSigDxAsyncFlushNotify[13] = {
    0x8B, 0x83, 0xF0, 0x00, 0x00, 0x00, // mov eax, dword ptr [rbx+0xF0]
    0x48, 0x8D, 0x4D, 0x20,       // lea rcx, [rbp+0x20]
    0x89, 0x45, 0x54,             // mov dword ptr [rbp+0x54], eax
};

constexpr uintptr_t kAddrDxAsyncDtorBegin      = 0x1405E21C0ULL;
constexpr uintptr_t kAddrDxAsyncDtorEnd        = 0x1405E22A4ULL;
constexpr uintptr_t kAddrDxAsyncDtorDrain      = 0x1405E2210ULL;
constexpr uint8_t   kSigDxAsyncDtorDrain[10]   = {
    0x48, 0x8D, 0x77, 0x78,       // lea rsi, [rdi+0x78]
    0x48, 0x8B, 0x1E,             // mov rbx, qword ptr [rsi]
    0x48, 0x3B, 0xDE,             // cmp rbx, rsi
};

constexpr uintptr_t kAddrDxAsyncCtorBegin        = 0x1405E1240ULL;
constexpr uintptr_t kAddrDxAsyncCtorEnd          = 0x1405E132CULL;
constexpr uintptr_t kAddrDxAsyncCtorPrio         = 0x1405E1318ULL;
constexpr uint8_t   kSigDxAsyncCtorPrio[12]      = {
    0x48, 0x8B, 0xCE,                   // mov rcx, rsi
    0xE8, 0xC0, 0x2D, 0xB5, 0xFF,       // call 0x1401340E0 (fb::Thread::setPriority)
    0x90,                               // nop
    0x48, 0x8B, 0xC7,                   // mov rax, rdi
};

constexpr uintptr_t kAddrDxAsyncEnqueueBegin     = 0x1405E5100ULL;
constexpr uintptr_t kAddrDxAsyncEnqueueEnd       = 0x1405E535AULL;
constexpr uintptr_t kAddrDxAsyncEnqueuePostPush  = 0x1405E5322ULL;
constexpr uint8_t   kSigDxAsyncEnqueuePostPush[10] = {
    0x49, 0x8D, 0x4D, 0x10,             // lea rcx, [r13+0x10]
    0xE8, 0x55, 0x16, 0xB8, 0xFF,       // call 0x140166980
    0x90,                               // nop
};

constexpr uintptr_t kOffDxAsyncRequestDone     = 0xF4ULL;
constexpr uint32_t  kDxAsyncWaitSpinIters      = 64u;
constexpr DWORD     kDxAsyncWaitCvTimeoutMs    = 2u;
constexpr uint32_t  kDxAsyncDtorMaxDrain       = 65536u;

// 5. DxRenderRwBufferView::ctor (0x1405E1570..0x1405E17C0) populates stack
// D3D11_UNORDERED_ACCESS_VIEW_DESC at [rbp-0x18] for all 5 texture UAV dimensions (2,3,4,5,8),
// then jumps past `lea r13, [rbp-0x18]` (0x1405E1725) and passes pDesc = NULL.
constexpr uintptr_t kAddrUavCtorBegin          = 0x1405E1570ULL;
constexpr uintptr_t kAddrUavCtorEnd            = 0x1405E17C0ULL;
constexpr uintptr_t kAddrUavDescResetMid       = 0x1405E1625ULL;
constexpr uintptr_t kAddrUavDescPassMid        = 0x1405E172CULL;
constexpr uint8_t   kSigUavDescReset[7]        = { 0x48, 0x63, 0x46, 0x44, 0x83, 0xF8, 0x05 };
constexpr uint8_t   kSigUavDescPass[7]         = { 0x48, 0x8B, 0x05, 0x5D, 0x5D, 0x75, 0x01 };

// 6. Guard NULL swapchain/output in Dx11SwapChain::createSwapChain (fall back to output 0)
// and NULL screen / prevWndProc in Dx11RenderDevice::handleWindowMessage (fall back to DefWindowProcW).
constexpr uintptr_t kAddrCreateSwapChainBegin     = 0x1405EB0F0ULL;
constexpr uintptr_t kAddrCreateSwapChainEnd       = 0x1405EB5D7ULL;
constexpr uintptr_t kAddrSwapChainNullSite        = 0x1405EB162ULL;
constexpr uintptr_t kAddrSwapChainFallbackOutput0 = 0x1405EB295ULL;
constexpr uint8_t   kSigSwapChainNull[13]         = {
    0x49, 0x8B, 0x04, 0x24, 0x48, 0x8B, 0xD7, 0x49,
    0x8B, 0xCC, 0xFF, 0x50, 0x78,
};

constexpr uintptr_t kAddrWndMsgBegin              = 0x1405F1190ULL;
constexpr uintptr_t kAddrWndMsgEnd                = 0x1405F11A4ULL;
constexpr uint8_t   kSigWndMsgProlog[15]          = {
    0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8B, 0xD1, 0x33,
    0xC9, 0x45, 0x8B, 0x5A, 0x30, 0x8B, 0xC1,
};

std::atomic<uint32_t>            g_activeRhiOptCalls{0u};
std::atomic<bool>                g_installed{false};
std::atomic<bool>                g_dx11Dot1Restored{false};
std::atomic<bool>                g_clearSbPatched{false};
std::atomic<uint32_t>            g_stateLeakPatchedMask{0u};

void OnUavDescResetMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    // Clear ViewDimension before the switch so fallback paths never trigger pDesc injection.
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(ctx.rbp - 0x14ULL, 0u);
}

void OnUavDescPassMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    if (ctx.r13 != 0u) {
        return;
    }
    uint32_t viewDim = 0u;
    if (ru::seh::SafeReadU32(ctx.rbp - 0x14ULL, viewDim) &&
        (viewDim == 2u || viewDim == 3u || viewDim == 4u || viewDim == 5u || viewDim == 8u)) {
        ctx.r13 = ctx.rbp - 0x18ULL;
    }
}

void OnSwapChainNullGuardMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    if (ctx.r12 == 0u) {
        // Fall back to output 0 via the FullscreenOutputIndex >= 0 branch so *rdi (m_dxgiOutput)
        // is populated instead of left NULL for FindClosestMatchingMode (0x1405EB26B).
        ctx.rcx = 0u;
        ctx.rip = kAddrSwapChainFallbackOutput0;
    }
}

bool HasValidDx11ScreenForHwnd(uintptr_t deviceAddr, HWND hwnd) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(deviceAddr)) {
        return false;
    }
    uint32_t  screenCount = 0u;
    uintptr_t screensBase = 0u;
    if (!ru::seh::SafeReadU32(deviceAddr + 0x30ULL, screenCount) ||
        screenCount == 0u ||
        screenCount > 64u ||
        !ru::seh::SafeReadPtr(deviceAddr + 0x38ULL, screensBase) ||
        !ru::seh::IsPlausibleUserPtr(screensBase)) {
        return false;
    }
    for (uint32_t i = 0u; i < screenCount; ++i) {
        const uintptr_t entryAddr = screensBase + static_cast<uintptr_t>(i) * 0xF0ULL;
        uintptr_t       entryHwnd = 0u;
        if (ru::seh::SafeReadPtr(entryAddr, entryHwnd) &&
            entryHwnd == reinterpret_cast<uintptr_t>(hwnd)) {
            uintptr_t prevWndProc = 0u;
            return ru::seh::SafeReadPtr(entryAddr + 0x08ULL, prevWndProc) &&
                   ru::seh::IsPlausibleUserPtr(prevWndProc);
        }
    }
    return false;
}

LRESULT __fastcall Hooked_Dx11HandleWindowMessage(
    uintptr_t self,
    HWND      hwnd,
    UINT      msg,
    WPARAM    wparam,
    LPARAM    lparam) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    if (!HasValidDx11ScreenForHwnd(self, hwnd)) {
        return (IsWindowUnicode(hwnd) != FALSE)
                   ? DefWindowProcW(hwnd, msg, wparam, lparam)
                   : DefWindowProcA(hwnd, msg, wparam, lparam);
    }
    if (*g_wndMsgNullScreenHook) {
        return g_wndMsgNullScreenHook->call<LRESULT>(self, hwnd, msg, wparam, lparam);
    }
    return (IsWindowUnicode(hwnd) != FALSE)
               ? DefWindowProcW(hwnd, msg, wparam, lparam)
               : DefWindowProcA(hwnd, msg, wparam, lparam);
}

void OnGpuFenceSpinGetDataMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    const uintptr_t origRsp = ctx.rsp + kSafetyHookMidRspShift;
    (void)ru::seh::WriteFieldSafeNoProtect<uint32_t>(origRsp + 0x20ULL, kD3d11AsyncGetDataDoNotFlush);
}

void* __fastcall Hooked_DxConstantBufferPoolCtor(void* self, void* device, void* allocator) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    if (self) {
        // Initialize uninitialized m_frameIndex (+0x28) + padding (+0x2C) before ctor runs.
        (void)ru::seh::WriteFieldSafeNoProtect<uint64_t>(reinterpret_cast<uintptr_t>(self) + 0x28ULL, 0ULL);
    }
    if (*g_cbPoolCtorHook) {
        return g_cbPoolCtorHook->call<void*>(self, device, allocator);
    }
    return self;
}

using FnRenderDeviceOwnership = void(__fastcall*)(void* device);
using FnJobManagerWaitForJob  = void(__fastcall*)(void* jobHandle);

void OnBuildDrawPassesWaitJobsMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);

    const uint32_t  count    = static_cast<uint32_t>(ctx.rdx & 0xFFFFFFFFULL);
    const uintptr_t jobsBase = static_cast<uintptr_t>(ctx.r8);
    const uintptr_t startOff = static_cast<uintptr_t>(ctx.r12);
    if (count == 0u || !ru::seh::IsPlausibleUserPtr(jobsBase)) {
        return;
    }

    uintptr_t devAddr     = 0ULL;
    uintptr_t vtableAddr  = 0ULL;
    uintptr_t acquireAddr = 0ULL;
    uintptr_t releaseAddr = 0ULL;
    if (!ru::seh::SafeReadPtr(kGlobalDx11RenderDevicePtr, devAddr) ||
        !ru::seh::IsPlausibleUserPtr(devAddr) ||
        !ru::seh::SafeReadPtr(devAddr, vtableAddr) ||
        !ru::seh::IsPlausibleUserPtr(vtableAddr) ||
        !ru::seh::SafeReadPtr(vtableAddr + 0x30ULL, acquireAddr) ||
        !ru::seh::SafeReadPtr(vtableAddr + 0x38ULL, releaseAddr) ||
        !ru::seh::IsPlausibleUserPtr(acquireAddr) ||
        !ru::seh::IsPlausibleUserPtr(releaseAddr)) {
        return;
    }

    auto* const dev        = reinterpret_cast<void*>(devAddr);
    auto* const fnAcquire  = reinterpret_cast<FnRenderDeviceOwnership>(acquireAddr);
    auto* const fnRelease  = reinterpret_cast<FnRenderDeviceOwnership>(releaseAddr);
    auto* const fnWaitJob  = reinterpret_cast<FnJobManagerWaitForJob>(kAddrJobManagerWaitForJob);

    fnRelease(dev);
    for (uint32_t i = 0u; i < count; ++i) {
        fnWaitJob(reinterpret_cast<void*>(jobsBase + startOff + static_cast<uintptr_t>(i) * kJobHandleStrideBytes));
    }
    fnAcquire(dev);

    ctx.rip = kAddrBuildDrawPassesWaitJobsDone;
}

void DecrementDxAsyncInFlight() noexcept {
    uint32_t cur = g_dxAsyncInFlightCount.load(std::memory_order_relaxed);
    while (cur > 0u) {
        if (g_dxAsyncInFlightCount.compare_exchange_weak(
                cur, cur - 1u, std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }
}

void NotifyDxAsyncWaiters() noexcept {
    // Lock order is acyclic: producer holds m_queueMutex -> leaf g_dxAsyncDoneLock;
    // waiter holds g_dxAsyncDoneLock only before acquiring m_queueMutex.
    std::atomic_thread_fence(std::memory_order_release);
    AcquireSRWLockExclusive(&g_dxAsyncDoneLock);
    ReleaseSRWLockExclusive(&g_dxAsyncDoneLock);
    WakeAllConditionVariable(&g_dxAsyncDoneCv);
}

void OnDxAsyncCtorPrioMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    // Raise DxAsyncResourceManager worker from BelowNormal (0) to Normal (1).
    ctx.rdx = 1ULL;
}

void OnDxAsyncEnqueueMid(SafetyHookContext&) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    g_dxAsyncInFlightCount.fetch_add(1u, std::memory_order_relaxed);
}

void OnDxAsyncWorkerCompletedMid(SafetyHookContext&) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    if (!g_dxAsyncWorkerPrioBoosted.exchange(true, std::memory_order_acq_rel)) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    }
    DecrementDxAsyncInFlight();
    NotifyDxAsyncWaiters();
}

void OnDxAsyncFlushCompletedMid(SafetyHookContext&) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    DecrementDxAsyncInFlight();
    NotifyDxAsyncWaiters();
}

void OnDxAsyncWaitForRequestMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    const uintptr_t reqAddr = static_cast<uintptr_t>(ctx.rdi);
    if (!ru::seh::IsPlausibleUserPtr(reqAddr)) {
        return;
    }

    uint8_t done = 0u;
    if (!ru::seh::SafeReadU8(reqAddr + kOffDxAsyncRequestDone, done)) {
        return;
    }

    if (done == 0u) {
        for (uint32_t i = 0u; i < kDxAsyncWaitSpinIters && done == 0u; ++i) {
            YieldProcessor();
            if (!ru::seh::SafeReadU8(reqAddr + kOffDxAsyncRequestDone, done)) {
                return;
            }
        }
        if (done == 0u) {
            bool readOk = true;
            AcquireSRWLockExclusive(&g_dxAsyncDoneLock);
            while ((readOk = ru::seh::SafeReadU8(reqAddr + kOffDxAsyncRequestDone, done)) &&
                   done == 0u) {
                (void)SleepConditionVariableSRW(
                    &g_dxAsyncDoneCv, &g_dxAsyncDoneLock, kDxAsyncWaitCvTimeoutMs, 0u);
            }
            ReleaseSRWLockExclusive(&g_dxAsyncDoneLock);
            if (!readOk) {
                return;
            }
        }
    }

    if (done != 0u) {
        std::atomic_thread_fence(std::memory_order_acquire);
        ctx.rip = kAddrDxAsyncWaitDone;
    }
}

void OnDxAsyncDtorDrainMid(SafetyHookContext& ctx) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeRhiOptCalls);
    if ((ctx.rax & 0xFFULL) == 0ULL || !ru::seh::IsPlausibleUserPtr(static_cast<uintptr_t>(ctx.rdi))) {
        return;
    }
    using FnFlushOne = bool(__fastcall*)(void*);
    auto* const fnFlushOne = reinterpret_cast<FnFlushOne>(kAddrDxAsyncFlushOne);
    auto* const self       = reinterpret_cast<void*>(ctx.rdi);
    for (uint32_t i = 0u; i < kDxAsyncDtorMaxDrain && fnFlushOne(self); ++i) {
    }
}

} // namespace

void InstallDx11RhiOpt() noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    bool anyInstalled = false;

    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrGpuFenceSpinGetDataCall,
            kAddrGpuFenceSpinChunkBeg,
            kAddrGpuFenceSpinChunkEnd,
            "Dx11RhiOpt::beginFrameAndWaitGpuFence",
            true)) {
        ru::hooks::HookTransaction fenceTx;
        fenceTx.SetDrainCounter(&g_activeRhiOptCalls);
        if (fenceTx.AddMidVerified(
                g_gpuFenceSpinHook,
                kAddrGpuFenceSpinGetDataCall,
                kSigGpuFenceSpinGetDataCall,
                sizeof(kSigGpuFenceSpinGetDataCall),
                &OnGpuFenceSpinGetDataMid,
                "Dx11RhiOpt::beginFrameAndWaitGpuFence")) {
            fenceTx.Commit();
            anyInstalled = true;
            ru::log::Info("Dx11RhiOpt: beginFrameAndWaitGpuFence DONOTFLUSH armed @ 0x%llX",
                          static_cast<unsigned long long>(kAddrGpuFenceSpinGetDataCall));
        }
    }

    // Restore DX11.1 CB offsetting & WRITE_NO_OVERWRITE instancing atomically alongside
    // the 3 retail DxConstantBufferPool bug fixes (both releaseMapping mutex leaks + ctor m_frameIndex)
    // and the WorldRenderer::buildDrawPasses thread-ownership deadlock fix.
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrDx11Dot1KillSwitch,
            kAddrCreateDeviceBegin,
            kAddrCreateDeviceEnd,
            "Dx11RhiOpt::createDevice",
            true) &&
        ru::hooks::VerifyFunctionPdata(
            kAddrCbPoolReleaseMapBegin,
            kAddrCbPoolReleaseMapEnd,
            "Dx11RhiOpt::DxConstantBufferPool::releaseMapping",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrBuildDrawPassesWaitJobs,
            kAddrBuildDrawPassesBegin,
            kAddrBuildDrawPassesEnd,
            "Dx11RhiOpt::WorldRenderer::buildDrawPasses",
            true)) {
        ru::hooks::HookTransaction dx111Tx;
        dx111Tx.SetDrainCounter(&g_activeRhiOptCalls);
        const bool ok =
            dx111Tx.AddBytePatchVerified(
                kAddrCbPoolLeakEmptyBranch,
                kExpectedCbPoolLeakEmpty,
                kPatchedCbPoolLeakEmpty,
                sizeof(kPatchedCbPoolLeakEmpty),
                "Dx11RhiOpt::cbPoolLeakEmpty") &&
            dx111Tx.AddBytePatchVerified(
                kAddrCbPoolLeakNotFoundRet,
                kExpectedCbPoolLeakReturn,
                kPatchedCbPoolLeakReturn,
                sizeof(kPatchedCbPoolLeakReturn),
                "Dx11RhiOpt::cbPoolLeakReturn") &&
            dx111Tx.AddInlineVerified(
                g_cbPoolCtorHook,
                kAddrCbPoolCtorBegin,
                kAddrCbPoolCtorEnd,
                kSigCbPoolCtor,
                sizeof(kSigCbPoolCtor),
                reinterpret_cast<void*>(&Hooked_DxConstantBufferPoolCtor),
                "Dx11RhiOpt::DxConstantBufferPool::ctor",
                true) &&
            dx111Tx.AddMidVerified(
                g_buildDrawPassesWaitHook,
                kAddrBuildDrawPassesWaitJobs,
                kSigBuildDrawPassesWaitJobs,
                sizeof(kSigBuildDrawPassesWaitJobs),
                &OnBuildDrawPassesWaitJobsMid,
                "Dx11RhiOpt::buildDrawPassesWaitReleaseOwnership") &&
            dx111Tx.AddBytePatchVerified(
                kAddrDx11Dot1KillSwitch,
                kExpectedDx11Dot1KillSwitch,
                kNop8,
                sizeof(kNop8),
                "Dx11RhiOpt::dx11Dot1KillSwitch");

        if (ok) {
            dx111Tx.Commit();
            g_dx11Dot1Restored.store(true, std::memory_order_release);
            anyInstalled = true;
            ru::log::Info("Dx11RhiOpt: restored DX11.1 CB offsetting & WRITE_NO_OVERWRITE instancing (with DxConstantBufferPool & buildDrawPasses ownership fixes).");
        } else {
            dx111Tx.Rollback();
            ru::log::Warn("Dx11RhiOpt: DX11.1 restoration verification failed; rolled back.");
        }
    }

    if (ru::hooks::VerifyFunctionPdata(
            kAddrRenderCtxClearBegin,
            kAddrRenderCtxClearEnd,
            "Dx11RhiOpt::Dx11RenderContext::clear",
            true)) {
        ru::hooks::HookTransaction clearTx;
        // Apply entry skip (which zeroes [rsp+0x40]) first so any concurrent thread reaching
        // 0x1405E738C before the second patch lands sees bit 0 == 0 in ~StringBuilder.
        const bool ok =
            clearTx.AddBytePatchVerified(
                kAddrRenderCtxClearSbStart,
                kExpectedClearSbStart,
                kPatchedClearSbStart,
                sizeof(kPatchedClearSbStart),
                "Dx11RhiOpt::clearSkipStringBuilder") &&
            clearTx.AddBytePatchVerified(
                kAddrRenderCtxClearSbDtor,
                kExpectedClearSbDtor,
                kPatchedClearSbDtor,
                sizeof(kPatchedClearSbDtor),
                "Dx11RhiOpt::clearNopStringBuilderDtor");
        if (ok) {
            clearTx.Commit();
            g_clearSbPatched.store(true, std::memory_order_release);
            anyInstalled = true;
            ru::log::Info("Dx11RhiOpt: skipped dead StringBuilder formatting in Dx11RenderContext::clear.");
        } else {
            clearTx.Rollback();
            ru::log::Warn("Dx11RhiOpt: Dx11RenderContext::clear patch verification failed; rolled back.");
        }
    }

    uint32_t leakMask = 0u;
    uint32_t leakPatchedCount = 0u;
    for (uint32_t i = 0u; i < 5u; ++i) {
        const auto& site = kStateCacheLeakSites[i];
        if (!ru::hooks::VerifyFunctionPdata(site.funcBegin, site.funcEnd, site.label, true)) {
            continue;
        }
        ru::hooks::HookTransaction leakTx;
        if (leakTx.AddBytePatchVerified(
                site.addRefSeqAddr,
                kExpectedExtraAddRef9,
                kNop9,
                sizeof(kNop9),
                site.label)) {
            leakTx.Commit();
            leakMask |= (1u << i);
            ++leakPatchedCount;
            anyInstalled = true;
        } else {
            leakTx.Rollback();
        }
    }
    if (leakPatchedCount != 0u) {
        g_stateLeakPatchedMask.store(leakMask, std::memory_order_release);
        ru::log::Info("Dx11RhiOpt: fixed %u/5 DX11 state cache +1 COM refcount leaks.", leakPatchedCount);
    }

    // Pass populated D3D11_UNORDERED_ACCESS_VIEW_DESC for texture UAVs instead of NULL.
    bool uavOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrUavDescResetMid, kAddrUavCtorBegin, kAddrUavCtorEnd, "DxRenderRwBufferView::ctor", true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrUavDescPassMid, kAddrUavCtorBegin, kAddrUavCtorEnd, "DxRenderRwBufferView::ctor", true)) {
        ru::hooks::HookTransaction uavTx;
        uavTx.SetDrainCounter(&g_activeRhiOptCalls, 200);
        if (uavTx.AddMidVerified(
                g_uavDescResetHook, kAddrUavDescResetMid, kSigUavDescReset, sizeof(kSigUavDescReset),
                &OnUavDescResetMid, "DxRenderRwBufferView::ctor(ResetUavDim)") &&
            uavTx.AddMidVerified(
                g_uavDescPassHook, kAddrUavDescPassMid, kSigUavDescPass, sizeof(kSigUavDescPass),
                &OnUavDescPassMid, "DxRenderRwBufferView::ctor(PassUavDesc)")) {
            uavTx.Commit();
            uavOk = true;
            anyInstalled = true;
        }
    }

    // Guard NULL output in createSwapChain and NULL screen in handleWindowMessage.
    bool scNullOk = false;
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrSwapChainNullSite, kAddrCreateSwapChainBegin, kAddrCreateSwapChainEnd, "Dx11SwapChain::createSwapChain", true)) {
        ru::hooks::HookTransaction scTx;
        scTx.SetDrainCounter(&g_activeRhiOptCalls, 200);
        if (scTx.AddMidVerified(
                g_swapChainNullGuardHook, kAddrSwapChainNullSite, kSigSwapChainNull, sizeof(kSigSwapChainNull),
                &OnSwapChainNullGuardMid, "Dx11SwapChain::createSwapChain(NullOutput)")) {
            scTx.Commit();
            scNullOk = true;
            anyInstalled = true;
        }
    }

    bool wndNullOk = false;
    {
        ru::hooks::HookTransaction wndTx;
        wndTx.SetDrainCounter(&g_activeRhiOptCalls, 200);
        if (wndTx.AddInlineVerified(
                g_wndMsgNullScreenHook,
                kAddrWndMsgBegin,
                kAddrWndMsgEnd,
                kSigWndMsgProlog,
                sizeof(kSigWndMsgProlog),
                reinterpret_cast<void*>(&Hooked_Dx11HandleWindowMessage),
                "Dx11RenderDevice::handleWindowMessage(NullScreen)",
                true)) {
            wndTx.Commit();
            wndNullOk = true;
            anyInstalled = true;
        }
    }
    ru::log::Info("Dx11RhiOpt: UAV desc and swapchain/window guards installed (uavDesc=%d, swapChainNull=%d, wndMsgNull=%d).",
                  uavOk ? 1 : 0, scNullOk ? 1 : 0, wndNullOk ? 1 : 0);

    // Replace DxAsyncResourceManager's sleep-spin and ID-order race with per-request m_done
    // waiting plus a full destructor drain. Arm completion wakeups before waiter/dtor hooks.
    if (ru::hooks::VerifyFunctionPdataContaining(
            kAddrDxAsyncWorkerNotify,
            kAddrDxAsyncWorkerBegin,
            kAddrDxAsyncWorkerEnd,
            "DxAsyncResourceManager::workerThreadEntry",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDxAsyncFlushNotify,
            kAddrDxAsyncFlushOne,
            kAddrDxAsyncFlushEnd,
            "DxAsyncResourceManager::flushOnePendingRequest",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDxAsyncWaitSpin,
            kAddrDxAsyncWaitBegin,
            kAddrDxAsyncWaitEnd,
            "DxAsyncResourceManager::waitForRequest",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDxAsyncDtorDrain,
            kAddrDxAsyncDtorBegin,
            kAddrDxAsyncDtorEnd,
            "DxAsyncResourceManager::~DxAsyncResourceManager",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDxAsyncCtorPrio,
            kAddrDxAsyncCtorBegin,
            kAddrDxAsyncCtorEnd,
            "DxAsyncResourceManager::ctor(Priority)",
            true) &&
        ru::hooks::VerifyFunctionPdataContaining(
            kAddrDxAsyncEnqueuePostPush,
            kAddrDxAsyncEnqueueBegin,
            kAddrDxAsyncEnqueueEnd,
            "DxAsyncResourceManager::enqueueCreate",
            true)) {
        ru::hooks::HookTransaction asyncTx;
        asyncTx.SetDrainCounter(&g_activeRhiOptCalls, 200);
        const bool ok =
            asyncTx.AddMidVerified(
                g_dxAsyncCtorPrioHook,
                kAddrDxAsyncCtorPrio,
                kSigDxAsyncCtorPrio,
                sizeof(kSigDxAsyncCtorPrio),
                &OnDxAsyncCtorPrioMid,
                "DxAsyncResourceManager::ctor(Priority)") &&
            asyncTx.AddMidVerified(
                g_dxAsyncEnqueueHook,
                kAddrDxAsyncEnqueuePostPush,
                kSigDxAsyncEnqueuePostPush,
                sizeof(kSigDxAsyncEnqueuePostPush),
                &OnDxAsyncEnqueueMid,
                "DxAsyncResourceManager::enqueueCreate(InFlight)") &&
            asyncTx.AddMidVerified(
                g_dxAsyncWorkerNotifyHook,
                kAddrDxAsyncWorkerNotify,
                kSigDxAsyncWorkerNotify,
                sizeof(kSigDxAsyncWorkerNotify),
                &OnDxAsyncWorkerCompletedMid,
                "DxAsyncResourceManager::workerThreadEntry(Notify)") &&
            asyncTx.AddMidVerified(
                g_dxAsyncFlushNotifyHook,
                kAddrDxAsyncFlushNotify,
                kSigDxAsyncFlushNotify,
                sizeof(kSigDxAsyncFlushNotify),
                &OnDxAsyncFlushCompletedMid,
                "DxAsyncResourceManager::flushOnePendingRequest(Notify)") &&
            asyncTx.AddMidVerified(
                g_dxAsyncWaitSpinHook,
                kAddrDxAsyncWaitSpin,
                kSigDxAsyncWaitSpin,
                sizeof(kSigDxAsyncWaitSpin),
                &OnDxAsyncWaitForRequestMid,
                "DxAsyncResourceManager::waitForRequest(CvWait)") &&
            asyncTx.AddMidVerified(
                g_dxAsyncDtorDrainHook,
                kAddrDxAsyncDtorDrain,
                kSigDxAsyncDtorDrain,
                sizeof(kSigDxAsyncDtorDrain),
                &OnDxAsyncDtorDrainMid,
                "DxAsyncResourceManager::~DxAsyncResourceManager(Drain)");
        if (ok) {
            asyncTx.Commit();
            anyInstalled = true;
            ru::log::Info("Dx11RhiOpt: installed DxAsyncResourceManager priority boost, in-flight tracking, wait, and drain fixes.");
        } else {
            asyncTx.Rollback();
            ru::log::Warn("Dx11RhiOpt: DxAsyncResourceManager verification failed; rolled back.");
        }
    }

    if (!anyInstalled) {
        g_installed.store(false, std::memory_order_release);
    }
}

uint32_t GetDxAsyncInFlightCount() noexcept {
    return g_dxAsyncInFlightCount.load(std::memory_order_relaxed);
}

} // namespace ru::display
