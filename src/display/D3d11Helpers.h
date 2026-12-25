// SPDX-License-Identifier: MIT
#pragma once

#include "core/Memory.h"

#include <d3d11_1.h>

#include <cstddef>
#include <cstdint>

namespace ru::display {

constexpr uint32_t kD3dCompileOptLevel3 = (1U << 15); // D3DCOMPILE_OPTIMIZATION_LEVEL3

using ru::mem::SafeRelease;

// Trivially destructible D3D11.1 constant-buffer slot snapshot that preserves dynamic
// ring-buffer sub-ranges (FirstConstant / NumConstants) bound via *SetConstantBuffers1.
// Deliberately has no destructor so it can be declared inside SEH (__try) functions;
// callers must invoke Release() after restoring.
template <UINT N>
struct SavedConstantBuffers {
    ID3D11Buffer* buffers[N]{};
    UINT          first[N]{};
    UINT          num[N]{};

    static bool IsSliced(ID3D11Buffer* buf, UINT firstConst, UINT numConsts) noexcept {
        return buf != nullptr &&
               numConsts >= 16u &&
               (numConsts & 15u) == 0u &&
               (firstConst & 15u) == 0u &&
               (firstConst != 0u || numConsts < 4096u);
    }

    bool HasAnySlice() const noexcept {
        for (UINT i = 0u; i < N; ++i) {
            if (IsSliced(buffers[i], first[i], num[i])) {
                return true;
            }
        }
        return false;
    }

    enum class Stage { VS, PS, CS };

    void SaveStage(Stage stage, ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1) noexcept {
        Release();
        if (ctx == nullptr) {
            return;
        }
        ID3D11DeviceContext1* localCtx1  = nullptr;
        ID3D11DeviceContext1* activeCtx1 = ctx1;
        if (activeCtx1 == nullptr &&
            SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                          reinterpret_cast<void**>(&localCtx1)))) {
            activeCtx1 = localCtx1;
        }
        if (activeCtx1 != nullptr) {
            switch (stage) {
            case Stage::VS: activeCtx1->VSGetConstantBuffers1(startSlot, N, buffers, first, num); break;
            case Stage::PS: activeCtx1->PSGetConstantBuffers1(startSlot, N, buffers, first, num); break;
            case Stage::CS: activeCtx1->CSGetConstantBuffers1(startSlot, N, buffers, first, num); break;
            }
        } else {
            switch (stage) {
            case Stage::VS: ctx->VSGetConstantBuffers(startSlot, N, buffers); break;
            case Stage::PS: ctx->PSGetConstantBuffers(startSlot, N, buffers); break;
            case Stage::CS: ctx->CSGetConstantBuffers(startSlot, N, buffers); break;
            }
        }
        SafeRelease(localCtx1);
    }

    void RestoreStage(Stage stage, ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1) const noexcept {
        if (ctx == nullptr) {
            return;
        }
        auto setPlain = [&](UINT slot, UINT count, ID3D11Buffer* const* bufs) noexcept {
            switch (stage) {
            case Stage::VS: ctx->VSSetConstantBuffers(slot, count, bufs); break;
            case Stage::PS: ctx->PSSetConstantBuffers(slot, count, bufs); break;
            case Stage::CS: ctx->CSSetConstantBuffers(slot, count, bufs); break;
            }
        };
        if (!HasAnySlice()) {
            setPlain(startSlot, N, buffers);
            return;
        }
        ID3D11DeviceContext1* localCtx1  = nullptr;
        ID3D11DeviceContext1* activeCtx1 = ctx1;
        if (activeCtx1 == nullptr &&
            SUCCEEDED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1),
                                          reinterpret_cast<void**>(&localCtx1)))) {
            activeCtx1 = localCtx1;
        }
        if (activeCtx1 != nullptr) {
            for (UINT i = 0u; i < N; ++i) {
                if (IsSliced(buffers[i], first[i], num[i])) {
                    switch (stage) {
                    case Stage::VS: activeCtx1->VSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]); break;
                    case Stage::PS: activeCtx1->PSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]); break;
                    case Stage::CS: activeCtx1->CSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]); break;
                    }
                } else {
                    setPlain(startSlot + i, 1u, &buffers[i]);
                }
            }
        } else {
            setPlain(startSlot, N, buffers);
        }
        SafeRelease(localCtx1);
    }

    void SaveVS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        SaveStage(Stage::VS, ctx, startSlot, ctx1);
    }

    void RestoreVS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        RestoreStage(Stage::VS, ctx, startSlot, ctx1);
    }

    void SavePS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        SaveStage(Stage::PS, ctx, startSlot, ctx1);
    }

    void RestorePS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        RestoreStage(Stage::PS, ctx, startSlot, ctx1);
    }

    void SaveCS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
        SaveStage(Stage::CS, ctx, startSlot, ctx1);
    }

    void RestoreCS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        RestoreStage(Stage::CS, ctx, startSlot, ctx1);
    }

    void Release() noexcept {
        for (UINT i = 0u; i < N; ++i) {
            SafeRelease(buffers[i]);
            first[i] = 0u;
            num[i]   = 0u;
        }
    }
};

// Compiles an HLSL shader using dynamically resolved D3DCompile from d3dcompiler_47/46/43.dll.
// Zero static d3dcompiler import dependency; caches the resolved module process-wide and never
// calls FreeLibrary during DLL_PROCESS_DETACH shutdown.
// Checks an in-memory DXBC bytecode cache (populated by PrecompileHlslShaderAsync or prior
// compiles) before invoking D3DCompile, deduplicating in-flight background compilations.
// On failure, logs an error prefixed with logTag, releases any partial output, and returns false.
bool CompileHlslShader(
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3) noexcept;

// Enqueues an HLSL shader for low-priority background precompilation into the in-memory DXBC
// cache so the render thread hits compiled bytecode instead of stalling on D3DCompile.
// Safe to call before D3D11 device creation; copies source/strings into the transient job.
void PrecompileHlslShaderAsync(
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    const D3D_SHADER_MACRO* defines = nullptr,
    uint32_t flags = kD3dCompileOptLevel3,
    bool highPriority = true) noexcept;

} // namespace ru::display
