// SPDX-License-Identifier: MIT
#include "loader/LoaderCommon.h"

#include "core/Config.h"
#include "core/EngineSettings.h"
#include "core/Logger.h"
#include "display/DisplayAndInputFix.h"

#include <windows.h>
#include <unknwn.h>

#include <filesystem>
#include <mutex>
#include <string>

namespace {

using FnDirectInput8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
using FnDllCanUnloadNow = HRESULT(WINAPI*)();
using FnDllGetClassObject = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
using FnDllRegisterServer = HRESULT(WINAPI*)();
using FnDllUnregisterServer = HRESULT(WINAPI*)();
using FnGetdfDIJoystick = const void*(WINAPI*)();

std::once_flag g_loadRealDllOnce;
HMODULE g_realDInput8 = nullptr;
FnDirectInput8Create g_pDirectInput8Create = nullptr;
FnDllCanUnloadNow g_pDllCanUnloadNow = nullptr;
FnDllGetClassObject g_pDllGetClassObject = nullptr;
FnDllRegisterServer g_pDllRegisterServer = nullptr;
FnDllUnregisterServer g_pDllUnregisterServer = nullptr;
FnGetdfDIJoystick g_pGetdfDIJoystick = nullptr;

std::string WideToUtf8(const std::wstring& wide) noexcept {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    return out;
}

void EnsureRealDInput8Loaded() {
    std::call_once(g_loadRealDllOnce, []() {
        wchar_t sysDir[MAX_PATH * 2]{};
        const UINT len = GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
        if (len == 0 || len >= std::size(sysDir)) {
            return;
        }
        const std::filesystem::path dllPath = std::filesystem::path(sysDir) / L"dinput8.dll";
        g_realDInput8 = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!g_realDInput8) {
            g_realDInput8 = LoadLibraryW(dllPath.c_str());
        }
        if (!g_realDInput8) {
            ru::log::Error("Failed to load system dinput8.dll from %s (err=%lu)", WideToUtf8(dllPath.native()).c_str(), GetLastError());
            return;
        }

        g_pDirectInput8Create = reinterpret_cast<FnDirectInput8Create>(GetProcAddress(g_realDInput8, "DirectInput8Create"));
        g_pDllCanUnloadNow = reinterpret_cast<FnDllCanUnloadNow>(GetProcAddress(g_realDInput8, "DllCanUnloadNow"));
        g_pDllGetClassObject = reinterpret_cast<FnDllGetClassObject>(GetProcAddress(g_realDInput8, "DllGetClassObject"));
        g_pDllRegisterServer = reinterpret_cast<FnDllRegisterServer>(GetProcAddress(g_realDInput8, "DllRegisterServer"));
        g_pDllUnregisterServer = reinterpret_cast<FnDllUnregisterServer>(GetProcAddress(g_realDInput8, "DllUnregisterServer"));
        g_pGetdfDIJoystick = reinterpret_cast<FnGetdfDIJoystick>(GetProcAddress(g_realDInput8, "GetdfDIJoystick"));
    });
}

} // namespace

extern "C" {

HRESULT WINAPI Proxy_DirectInput8Create(
    HINSTANCE hinst,
    DWORD dwVersion,
    REFIID riidltf,
    LPVOID* ppvOut,
    LPUNKNOWN punkOuter) {
    if (ru::loader::IsRivalsActiveForProcess()) {
        ru::engine::TriggerEngineReadyIfUnpacked();
    }

    EnsureRealDInput8Loaded();
    if (!g_pDirectInput8Create) {
        return E_FAIL;
    }

    const HRESULT hr = g_pDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
    if (SUCCEEDED(hr) && punkOuter == nullptr && ppvOut && *ppvOut &&
        ru::loader::IsRivalsActiveForProcess() &&
        ru::Config::Get().fixKeyboardInput) {
        ru::display::WrapDirectInput8Interface(riidltf, ppvOut);
    }
    return hr;
}

HRESULT WINAPI Proxy_DllCanUnloadNow() {
    if (ru::loader::IsRivalsActiveForProcess()) {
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
