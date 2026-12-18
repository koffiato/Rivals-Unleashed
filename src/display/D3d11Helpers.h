// SPDX-License-Identifier: MIT
#pragma once

#include <d3d11_1.h>

#include <cstddef>
#include <cstdint>

namespace ru::display {

constexpr uint32_t kD3dCompileOptLevel3 = (1U << 15); // D3DCOMPILE_OPTIMIZATION_LEVEL3

template <typename T>
inline void SafeRelease(T*& ptr) noexcept {
    if (ptr != nullptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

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

    void SavePS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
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
            activeCtx1->PSGetConstantBuffers1(startSlot, N, buffers, first, num);
        } else {
            ctx->PSGetConstantBuffers(startSlot, N, buffers);
        }
        SafeRelease(localCtx1);
    }

    void RestorePS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        if (ctx == nullptr) {
            return;
        }
        if (!HasAnySlice()) {
            ctx->PSSetConstantBuffers(startSlot, N, buffers);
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
                    activeCtx1->PSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]);
                } else {
                    ctx->PSSetConstantBuffers(startSlot + i, 1u, &buffers[i]);
                }
            }
        } else {
            ctx->PSSetConstantBuffers(startSlot, N, buffers);
        }
        SafeRelease(localCtx1);
    }

    void SaveCS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) noexcept {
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
            activeCtx1->CSGetConstantBuffers1(startSlot, N, buffers, first, num);
        } else {
            ctx->CSGetConstantBuffers(startSlot, N, buffers);
        }
        SafeRelease(localCtx1);
    }

    void RestoreCS(ID3D11DeviceContext* ctx, UINT startSlot, ID3D11DeviceContext1* ctx1 = nullptr) const noexcept {
        if (ctx == nullptr) {
            return;
        }
        if (!HasAnySlice()) {
            ctx->CSSetConstantBuffers(startSlot, N, buffers);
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
                    activeCtx1->CSSetConstantBuffers1(startSlot + i, 1u, &buffers[i], &first[i], &num[i]);
                } else {
                    ctx->CSSetConstantBuffers(startSlot + i, 1u, &buffers[i]);
                }
            }
        } else {
            ctx->CSSetConstantBuffers(startSlot, N, buffers);
        }
        SafeRelease(localCtx1);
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

// Stops background precompilation and optionally releases cached DXBC blobs.
// Pass inDllMain=true under DLL_PROCESS_DETACH to avoid waiting on threads under Loader Lock.
void ShutdownD3d11ShaderCache(bool inDllMain) noexcept;

} // namespace ru::display
