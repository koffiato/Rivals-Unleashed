// SPDX-License-Identifier: MIT
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <unknwn.h>

#include <cstddef>
#include <cstdint>
#include <cwchar>

namespace {

using FnDirectInput8Create  = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using FnDllCanUnloadNow     = HRESULT(WINAPI*)();
using FnDllGetClassObject   = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
using FnDllRegisterServer   = HRESULT(WINAPI*)();
using FnDllUnregisterServer = HRESULT(WINAPI*)();
using FnGetdfDIJoystick     = const void*(WINAPI*)();

INIT_ONCE             g_loadRealOnce        = INIT_ONCE_STATIC_INIT;
HMODULE               g_realDInput8         = nullptr;
FnDirectInput8Create  g_pDirectInput8Create = nullptr;
FnDllCanUnloadNow     g_pDllCanUnloadNow    = nullptr;
FnDllGetClassObject   g_pDllGetClassObject  = nullptr;
FnDllRegisterServer   g_pDllRegisterServer  = nullptr;
FnDllUnregisterServer g_pDllUnregisterServer = nullptr;
FnGetdfDIJoystick     g_pGetdfDIJoystick    = nullptr;

HANDLE        g_singleInstanceMutex = nullptr;
volatile LONG g_loadedAnyAsi        = 0;

constexpr size_t kMaxPathCap  = MAX_PATH * 4;
constexpr size_t kMaxAsiFiles = 128;

wchar_t g_scriptsNames[kMaxAsiFiles][MAX_PATH]{};
size_t  g_scriptsCount = 0;
wchar_t g_rootNames[kMaxAsiFiles][MAX_PATH]{};
size_t  g_rootCount    = 0;

bool CopyWide(wchar_t* dst, size_t dstCap, const wchar_t* src) noexcept {
    if (!dst || dstCap == 0 || !src) {
        return false;
    }
    const size_t len = std::wcslen(src);
    if (len >= dstCap) {
        return false;
    }
    std::wmemcpy(dst, src, len + 1);
    return true;
}

bool AppendWide(wchar_t* dst, size_t dstCap, const wchar_t* suffix) noexcept {
    if (!dst || dstCap == 0 || !suffix) {
        return false;
    }
    const size_t dstLen = std::wcslen(dst);
    const size_t sufLen = std::wcslen(suffix);
    if (dstLen + sufLen >= dstCap) {
        return false;
    }
    std::wmemcpy(dst + dstLen, suffix, sufLen + 1);
    return true;
}

bool BuildJoinedPath(wchar_t* dst, size_t dstCap, const wchar_t* dir, const wchar_t* name) noexcept {
    if (!CopyWide(dst, dstCap, dir)) {
        return false;
    }
    const size_t len = std::wcslen(dst);
    if (len > 0 && dst[len - 1] != L'\\' && dst[len - 1] != L'/') {
        if (!AppendWide(dst, dstCap, L"\\")) {
            return false;
        }
    }
    return AppendWide(dst, dstCap, name);
}

bool GetModuleDir(HMODULE mod, wchar_t* outDir, size_t outCap) noexcept {
    wchar_t fullPath[kMaxPathCap]{};
    const DWORD len = GetModuleFileNameW(mod, fullPath, static_cast<DWORD>(kMaxPathCap));
    if (len == 0 || len >= kMaxPathCap) {
        return false;
    }
    size_t lastSlash = len;
    while (lastSlash > 0 && fullPath[lastSlash - 1] != L'\\' && fullPath[lastSlash - 1] != L'/') {
        --lastSlash;
    }
    if (lastSlash == 0) {
        return false;
    }
    size_t end = lastSlash;
    while (end > 3 && (fullPath[end - 1] == L'\\' || fullPath[end - 1] == L'/')) {
        --end;
    }
    if (end >= outCap) {
        return false;
    }
    std::wmemcpy(outDir, fullPath, end);
    outDir[end] = L'\0';
    return true;
}

bool EndsWithAsi(const wchar_t* fileName) noexcept {
    if (!fileName) {
        return false;
    }
    const size_t len = std::wcslen(fileName);
    if (len < 4) {
        return false;
    }
    return _wcsicmp(fileName + len - 4, L".asi") == 0;
}

void SortNames(wchar_t names[][MAX_PATH], size_t count) noexcept {
    for (size_t i = 1; i < count; ++i) {
        wchar_t key[MAX_PATH]{};
        CopyWide(key, MAX_PATH, names[i]);
        size_t j = i;
        while (j > 0 && _wcsicmp(names[j - 1], key) > 0) {
            CopyWide(names[j], MAX_PATH, names[j - 1]);
            --j;
        }
        CopyWide(names[j], MAX_PATH, key);
    }
}

bool ContainsName(const wchar_t names[][MAX_PATH], size_t count, const wchar_t* target) noexcept {
    for (size_t i = 0; i < count; ++i) {
        if (_wcsicmp(names[i], target) == 0) {
            return true;
        }
    }
    return false;
}

void FormatPidMutexName(wchar_t* outBuf, size_t outCap, DWORD pid) noexcept {
    static constexpr wchar_t kPrefix[] = L"Local\\RivalsAsiLoader_Loaded_";
    CopyWide(outBuf, outCap, kPrefix);
    wchar_t digits[16]{};
    size_t n = 0;
    DWORD v = pid;
    if (v == 0) {
        digits[n++] = L'0';
    } else {
        while (v > 0 && n < 15) {
            digits[n++] = static_cast<wchar_t>(L'0' + (v % 10u));
            v /= 10u;
        }
    }
    size_t pos = std::wcslen(outBuf);
    while (n > 0 && pos + 1 < outCap) {
        outBuf[pos++] = digits[--n];
    }
    outBuf[pos] = L'\0';
}

size_t CollectAsiFiles(const wchar_t* dirPath, wchar_t outNames[][MAX_PATH], size_t maxFiles) noexcept {
    wchar_t pattern[kMaxPathCap]{};
    if (!BuildJoinedPath(pattern, kMaxPathCap, dirPath, L"*.asi")) {
        return 0;
    }

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        return 0;
    }

    size_t count = 0;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        if (!EndsWithAsi(fd.cFileName)) {
            continue;
        }
        if (count < maxFiles) {
            if (CopyWide(outNames[count], MAX_PATH, fd.cFileName)) {
                ++count;
            }
        }
    } while (FindNextFileW(hFind, &fd) != FALSE);

    FindClose(hFind);
    SortNames(outNames, count);
    return count;
}

void LoadAsiPlugin(const wchar_t* dirPath, const wchar_t* fileName) noexcept {
    wchar_t fullPath[kMaxPathCap]{};
    if (!BuildJoinedPath(fullPath, kMaxPathCap, dirPath, fileName)) {
        return;
    }
    HMODULE mod = LoadLibraryExW(fullPath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) {
        mod = LoadLibraryW(fullPath);
    }
    if (mod != nullptr) {
        InterlockedExchange(&g_loadedAnyAsi, 1);
    }
}

BOOL CALLBACK LoadRealDInput8Callback(PINIT_ONCE, PVOID, PVOID*) noexcept {
    wchar_t sysDir[kMaxPathCap]{};
    const UINT len = GetSystemDirectoryW(sysDir, static_cast<UINT>(kMaxPathCap));
    if (len == 0 || len >= kMaxPathCap) {
        return TRUE;
    }

    wchar_t dllPath[kMaxPathCap]{};
    if (!BuildJoinedPath(dllPath, kMaxPathCap, sysDir, L"dinput8.dll")) {
        return TRUE;
    }

    g_realDInput8 = LoadLibraryExW(dllPath, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g_realDInput8) {
        g_realDInput8 = LoadLibraryW(dllPath);
    }
    if (!g_realDInput8) {
        return TRUE;
    }

    g_pDirectInput8Create  = reinterpret_cast<FnDirectInput8Create>(GetProcAddress(g_realDInput8, "DirectInput8Create"));
    g_pDllCanUnloadNow     = reinterpret_cast<FnDllCanUnloadNow>(GetProcAddress(g_realDInput8, "DllCanUnloadNow"));
    g_pDllGetClassObject   = reinterpret_cast<FnDllGetClassObject>(GetProcAddress(g_realDInput8, "DllGetClassObject"));
    g_pDllRegisterServer   = reinterpret_cast<FnDllRegisterServer>(GetProcAddress(g_realDInput8, "DllRegisterServer"));
    g_pDllUnregisterServer = reinterpret_cast<FnDllUnregisterServer>(GetProcAddress(g_realDInput8, "DllUnregisterServer"));
    g_pGetdfDIJoystick     = reinterpret_cast<FnGetdfDIJoystick>(GetProcAddress(g_realDInput8, "GetdfDIJoystick"));
    return TRUE;
}

void EnsureRealDInput8Loaded() noexcept {
    InitOnceExecuteOnce(&g_loadRealOnce, &LoadRealDInput8Callback, nullptr, nullptr);
}

void OnProcessAttach(HINSTANCE hinstDLL) noexcept {
    DisableThreadLibraryCalls(hinstDLL);

    wchar_t exeDir[kMaxPathCap]{};
    wchar_t loaderDir[kMaxPathCap]{};
    if (!GetModuleDir(nullptr, exeDir, kMaxPathCap) ||
        !GetModuleDir(hinstDLL, loaderDir, kMaxPathCap)) {
        return;
    }

    // Helper executables living in subdirectories (such as Core/) only get DirectInput8 forwarding.
    if (_wcsicmp(exeDir, loaderDir) != 0) {
        return;
    }

    wchar_t mutexName[96]{};
    FormatPidMutexName(mutexName, sizeof(mutexName) / sizeof(mutexName[0]), GetCurrentProcessId());
    HANDLE hMutex = CreateMutexW(nullptr, FALSE, mutexName);
    if (!hMutex) {
        return;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return;
    }
    g_singleInstanceMutex = hMutex;

    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&OnProcessAttach),
            &pinned)) {
        CloseHandle(hMutex);
        g_singleInstanceMutex = nullptr;
        return;
    }

    wchar_t scriptsDir[kMaxPathCap]{};
    if (BuildJoinedPath(scriptsDir, kMaxPathCap, loaderDir, L"Scripts")) {
        g_scriptsCount = CollectAsiFiles(scriptsDir, g_scriptsNames, kMaxAsiFiles);
        for (size_t i = 0; i < g_scriptsCount; ++i) {
            LoadAsiPlugin(scriptsDir, g_scriptsNames[i]);
        }
    }

    g_rootCount = CollectAsiFiles(loaderDir, g_rootNames, kMaxAsiFiles);
    for (size_t i = 0; i < g_rootCount; ++i) {
        if (ContainsName(g_scriptsNames, g_scriptsCount, g_rootNames[i])) {
            continue;
        }
        LoadAsiPlugin(loaderDir, g_rootNames[i]);
    }
}

void OnProcessDetach(LPVOID lpvReserved) noexcept {
    if (lpvReserved != nullptr) {
        return;
    }
    if (g_singleInstanceMutex != nullptr) {
        CloseHandle(g_singleInstanceMutex);
        g_singleInstanceMutex = nullptr;
    }
}

} // namespace

extern "C" {

HRESULT WINAPI Proxy_DirectInput8Create(
    HINSTANCE hinst,
    DWORD dwVersion,
    REFIID riidltf,
    LPVOID* ppvOut,
    LPUNKNOWN punkOuter) {
    EnsureRealDInput8Loaded();
    return g_pDirectInput8Create
        ? g_pDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter)
        : E_FAIL;
}

HRESULT WINAPI Proxy_DllCanUnloadNow() {
    if (InterlockedCompareExchange(&g_loadedAnyAsi, 0, 0) != 0) {
        return S_FALSE;
    }
    EnsureRealDInput8Loaded();
    return g_pDllCanUnloadNow ? g_pDllCanUnloadNow() : S_FALSE;
}

HRESULT WINAPI Proxy_DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    EnsureRealDInput8Loaded();
    return g_pDllGetClassObject ? g_pDllGetClassObject(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI Proxy_DllRegisterServer() {
    EnsureRealDInput8Loaded();
    return g_pDllRegisterServer ? g_pDllRegisterServer() : E_FAIL;
}

HRESULT WINAPI Proxy_DllUnregisterServer() {
    EnsureRealDInput8Loaded();
    return g_pDllUnregisterServer ? g_pDllUnregisterServer() : E_FAIL;
}

const void* WINAPI Proxy_GetdfDIJoystick() {
    EnsureRealDInput8Loaded();
    return g_pGetdfDIJoystick ? g_pGetdfDIJoystick() : nullptr;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        OnProcessAttach(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        OnProcessDetach(lpvReserved);
    }
    return TRUE;
}
