// SPDX-License-Identifier: MIT
#include "display/D3d11Helpers.h"

#include "core/Logger.h"

#include <windows.h>

namespace ru::display {
namespace {

using FnD3DCompile = HRESULT(WINAPI*)(
    LPCVOID pSrcData,
    SIZE_T SrcDataSize,
    LPCSTR pSourceName,
    const D3D_SHADER_MACRO* pDefines,
    ID3DInclude* pInclude,
    LPCSTR pEntrypoint,
    LPCSTR pTarget,
    UINT Flags1,
    UINT Flags2,
    ID3DBlob** ppCode,
    ID3DBlob** ppErrorMsgs);

SRWLOCK      g_compilerLock = SRWLOCK_INIT;
FnD3DCompile g_fnD3DCompile = nullptr;

FnD3DCompile ResolveD3DCompile(const char* logTag) noexcept {
    AcquireSRWLockShared(&g_compilerLock);
    FnD3DCompile fn = g_fnD3DCompile;
    ReleaseSRWLockShared(&g_compilerLock);
    if (fn != nullptr) {
        return fn;
    }

    AcquireSRWLockExclusive(&g_compilerLock);
    if (g_fnD3DCompile != nullptr) {
        fn = g_fnD3DCompile;
        ReleaseSRWLockExclusive(&g_compilerLock);
        return fn;
    }

    static constexpr const wchar_t* kCompilerDlls[] = {
        L"d3dcompiler_47.dll",
        L"d3dcompiler_46.dll",
        L"d3dcompiler_43.dll",
    };

    for (const wchar_t* dll : kCompilerDlls) {
        HMODULE mod = GetModuleHandleW(dll);
        bool loadedHere = false;
        if (mod == nullptr) {
            mod = LoadLibraryW(dll);
            loadedHere = (mod != nullptr);
        }
        if (mod != nullptr) {
            auto resolved = reinterpret_cast<FnD3DCompile>(GetProcAddress(mod, "D3DCompile"));
            if (resolved != nullptr) {
                // Intentionally keep the compiler module loaded for process lifetime so
                // subsystem shutdown under DLL_PROCESS_DETACH never calls FreeLibrary.
                g_fnD3DCompile = resolved;
                ReleaseSRWLockExclusive(&g_compilerLock);
                return resolved;
            }
            if (loadedHere) {
                FreeLibrary(mod);
            }
        }
    }

    ReleaseSRWLockExclusive(&g_compilerLock);
    log::Error("%s: unable to locate D3DCompile in d3dcompiler_47/46/43.dll (err=%lu).",
               (logTag != nullptr) ? logTag : "D3d11Helpers",
               GetLastError());
    return nullptr;
}

} // namespace

bool CompileHlslShader(
    const char* logTag,
    const char* source,
    size_t sourceLen,
    const char* sourceName,
    const char* entryPoint,
    const char* target,
    ID3DBlob*& outBlob,
    const D3D_SHADER_MACRO* defines,
    uint32_t flags) noexcept {
    outBlob = nullptr;
    const char* tag = (logTag != nullptr) ? logTag : "D3d11Helpers";
    if (source == nullptr || sourceLen == 0u || entryPoint == nullptr || target == nullptr) {
        return false;
    }

    const FnD3DCompile fnCompile = ResolveD3DCompile(tag);
    if (fnCompile == nullptr) {
        return false;
    }

    ID3DBlob* errBlob = nullptr;
    const HRESULT hr = fnCompile(
        source,
        sourceLen,
        (sourceName != nullptr) ? sourceName : entryPoint,
        defines,
        nullptr,
        entryPoint,
        target,
        flags,
        0u,
        &outBlob,
        &errBlob);

    if (FAILED(hr) || outBlob == nullptr) {
        const char* errText = (errBlob != nullptr && errBlob->GetBufferPointer() != nullptr)
                                  ? static_cast<const char*>(errBlob->GetBufferPointer())
                                  : "(no compiler message)";
        log::Error("%s: HLSL compile failed [%s:%s (%s)] hr=0x%08lX: %s",
                   tag,
                   (sourceName != nullptr) ? sourceName : entryPoint,
                   entryPoint,
                   target,
                   static_cast<unsigned long>(hr),
                   errText);
        SafeRelease(errBlob);
        SafeRelease(outBlob);
        return false;
    }

    SafeRelease(errBlob);
    return true;
}

} // namespace ru::display
