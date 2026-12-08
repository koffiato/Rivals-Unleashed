// SPDX-License-Identifier: MIT
#include "frostbite/TerrainVtFix.h"

#include "core/EngineSettings.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/SehMemory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <cstdint>
#include <cstring>
#include <type_traits>

namespace ru::frostbite {
namespace {

constexpr uintptr_t kRdataStart = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd   = 0x1419F0288ULL;

// Verified VisualTerrain / TerrainTextureTree addresses in NFS14.exe v1.4.0.0 x64:
// - 0x14063F829 (6B `2B B3 50 02 00 00` = `sub esi, [rbx+0x250]`), mid-hook @ 0x14063F82F
// - 0x1406418CD (7B `44 2B AF 50 02 00 00` = `sub r13d, [rdi+0x250]`), mid-hook @ 0x1406418D4
// - 0x140635F7B (8B `48 8B 56 18 48 8B 4E 10` = `mov rdx, [rsi+0x18]; mov rcx, [rsi+0x10]` in VisualTerrain::applySettings)
constexpr uintptr_t kAddrTerrainVtRetire1Insn   = 0x14063F829ULL;
constexpr uintptr_t kAddrTerrainVtRetire1Hook   = 0x14063F82FULL;
constexpr uintptr_t kAddrTerrainVtRetire2Insn   = 0x1406418CDULL;
constexpr uintptr_t kAddrTerrainVtRetire2Hook   = 0x1406418D4ULL;
constexpr uintptr_t kAddrVisualTerrainApplyCopy = 0x140635F7BULL;

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookMid>>);
ru::NoDestruct<SafetyHookMid> g_terrainVtRetire1Hook{};
ru::NoDestruct<SafetyHookMid> g_terrainVtRetire2Hook{};
ru::NoDestruct<SafetyHookMid> g_visualTerrainApplyHook{};
std::atomic<uint32_t>         g_activeTerrainCalls{0};

ru::seh::FaultSite g_vtReadSourceFault{"TerrainVtFix::ReadSourceSettings"};

void OnTerrainVtRetire1(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    if (!ru::seh::IsPlausibleUserPtr(ctx.rbx)) {
        return;
    }
    const uint32_t waitFrames = ru::engine::GetTerrainVtSlotWaitFrames();
    const uint32_t fc         = *reinterpret_cast<const uint32_t*>(ctx.rbx + 0x178ULL);
    ctx.rsi                   = static_cast<uintptr_t>((fc > waitFrames) ? (fc - waitFrames) : 0u);
}

void OnTerrainVtRetire2(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    if (!ru::seh::IsPlausibleUserPtr(ctx.rdi)) {
        return;
    }
    const uint32_t waitFrames = ru::engine::GetTerrainVtSlotWaitFrames();
    const uint32_t fc         = *reinterpret_cast<const uint32_t*>(ctx.rdi + 0x178ULL);
    ctx.r13                   = static_cast<uintptr_t>((fc > waitFrames) ? (fc - waitFrames) : 0u);
}

uint8_t* ReadVisualTerrainSourceSettingsSeh(uintptr_t visualTerrainAddr) noexcept {
    if (!ru::seh::IsPlausibleUserPtr(visualTerrainAddr)) {
        return nullptr;
    }
    __try {
        auto* src         = *reinterpret_cast<uint8_t* const*>(visualTerrainAddr + 0x18ULL);
        const auto srcAddr = reinterpret_cast<uintptr_t>(src);
        if (!ru::seh::IsPlausibleUserPtr(srcAddr)) {
            return nullptr;
        }
        const uintptr_t vft = *reinterpret_cast<const uintptr_t*>(srcAddr);
        if (!mem::IsRangeWithin(vft, sizeof(uintptr_t), kRdataStart, kRdataEnd)) {
            return nullptr;
        }
        (void)*reinterpret_cast<const volatile uint8_t*>(srcAddr + 0xD0ULL);
        return src;
    } __except (ru::seh::RecordFaultFilter(g_vtReadSourceFault, GetExceptionCode())) {
        return nullptr;
    }
}

void OnVisualTerrainApplySettings(SafetyHookContext& ctx) {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeTerrainCalls);
    uint8_t* srcBytes = ReadVisualTerrainSourceSettingsSeh(ctx.rsi);
    if (!srcBytes) {
        return;
    }
    ru::engine::ClampVisualTerrainSettings(
        srcBytes,
        ru::engine::GetTerrainVtSlotWaitFrames(),
        "VisualTerrain::applySettings");
}

} // namespace

void InstallVisualTerrainHooks() {
    if (!mem::IsMainExecutableRivalsX64()) {
        return;
    }

    static constexpr uint8_t kExpectedRetire1Bytes[6] = {
        0x2B, 0xB3, 0x50, 0x02, 0x00, 0x00,
    };
    static constexpr uint8_t kExpectedRetire2Bytes[7] = {
        0x44, 0x2B, 0xAF, 0x50, 0x02, 0x00, 0x00,
    };
    static constexpr uint8_t kExpectedApplyCopyBytes[8] = {
        0x48, 0x8B, 0x56, 0x18, 0x48, 0x8B, 0x4E, 0x10,
    };

    if (mem::IsMemoryReadable(kAddrTerrainVtRetire1Insn, 24) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrTerrainVtRetire1Insn), kExpectedRetire1Bytes, sizeof(kExpectedRetire1Bytes)) == 0) {
        g_terrainVtRetire1Hook = safetyhook::create_mid(
            reinterpret_cast<void*>(kAddrTerrainVtRetire1Hook),
            &OnTerrainVtRetire1);
    } else {
        log::Warn("VisualTerrainFix: signature mismatch at 0x%llX; skipping retire1 hook.",
                  static_cast<unsigned long long>(kAddrTerrainVtRetire1Insn));
    }

    if (mem::IsMemoryReadable(kAddrTerrainVtRetire2Insn, 24) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrTerrainVtRetire2Insn), kExpectedRetire2Bytes, sizeof(kExpectedRetire2Bytes)) == 0) {
        g_terrainVtRetire2Hook = safetyhook::create_mid(
            reinterpret_cast<void*>(kAddrTerrainVtRetire2Hook),
            &OnTerrainVtRetire2);
    } else {
        log::Warn("VisualTerrainFix: signature mismatch at 0x%llX; skipping retire2 hook.",
                  static_cast<unsigned long long>(kAddrTerrainVtRetire2Insn));
    }

    if (mem::IsMemoryReadable(kAddrVisualTerrainApplyCopy, 24) &&
        std::memcmp(reinterpret_cast<const void*>(kAddrVisualTerrainApplyCopy), kExpectedApplyCopyBytes, sizeof(kExpectedApplyCopyBytes)) == 0) {
        g_visualTerrainApplyHook = safetyhook::create_mid(
            reinterpret_cast<void*>(kAddrVisualTerrainApplyCopy),
            &OnVisualTerrainApplySettings);
    } else {
        log::Warn("VisualTerrainFix: signature mismatch at 0x%llX; skipping applySettings hook.",
                  static_cast<unsigned long long>(kAddrVisualTerrainApplyCopy));
    }

    log::Info(
        "VisualTerrainFix: hooks armed (Retire1=%d @ 0x%llX, Retire2=%d @ 0x%llX, ApplySettings=%d @ 0x%llX, initialWaitFrames=%u).",
        g_terrainVtRetire1Hook ? 1 : 0,
        static_cast<unsigned long long>(kAddrTerrainVtRetire1Hook),
        g_terrainVtRetire2Hook ? 1 : 0,
        static_cast<unsigned long long>(kAddrTerrainVtRetire2Hook),
        g_visualTerrainApplyHook ? 1 : 0,
        static_cast<unsigned long long>(kAddrVisualTerrainApplyCopy),
        ru::engine::GetTerrainVtSlotWaitFrames());
}

void ShutdownVisualTerrainHooks() {
    if (*g_visualTerrainApplyHook) {
        g_visualTerrainApplyHook->disable();
    }
    if (*g_terrainVtRetire2Hook) {
        g_terrainVtRetire2Hook->disable();
    }
    if (*g_terrainVtRetire1Hook) {
        g_terrainVtRetire1Hook->disable();
    }
    if (ru::hooks::DrainActiveCalls(g_activeTerrainCalls, 200)) {
        g_visualTerrainApplyHook->reset();
        g_terrainVtRetire2Hook->reset();
        g_terrainVtRetire1Hook->reset();
    } else {
        log::Warn("VisualTerrainFix: shutdown drain timed out; retaining disabled mid-hook stubs.");
    }
}

} // namespace ru::frostbite
