// SPDX-License-Identifier: MIT
#pragma once

#include <d3d11.h>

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

// Compiles an HLSL shader using dynamically resolved D3DCompile from d3dcompiler_47/46/43.dll.
// Zero static d3dcompiler import dependency; caches the resolved module process-wide and never
// calls FreeLibrary during DLL_PROCESS_DETACH shutdown.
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

} // namespace ru::display
