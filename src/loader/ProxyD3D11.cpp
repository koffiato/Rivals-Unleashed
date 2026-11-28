// SPDX-License-Identifier: MIT
#include "loader/LoaderCommon.h"

#include "core/EngineSettings.h"
#include "core/Logger.h"

#include <windows.h>
#include <d3d11.h>
#include <inspectable.h>

#include <filesystem>
#include <mutex>

namespace {

using FnD3D11CreateDevice = PFN_D3D11_CREATE_DEVICE;
using FnD3D11CreateDeviceAndSwapChain = PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN;
using FnD3D11CoreCreateDevice = HRESULT(WINAPI*)(IDXGIFactory*, IDXGIAdapter*, UINT, const D3D_FEATURE_LEVEL*, UINT, ID3D11Device**);
using FnD3D11CoreCreateLayeredDevice = HRESULT(WINAPI*)(const void*, DWORD, const void*, REFIID, void**);
using FnD3D11CoreGetLayeredDeviceSize = SIZE_T(WINAPI*)(const void*, DWORD);
using FnD3D11CoreRegisterLayers = HRESULT(WINAPI*)(const void*, DWORD);
using FnCreateDirect3D11DeviceFromDXGIDevice = HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);
using FnCreateDirect3D11SurfaceFromDXGISurface = HRESULT(WINAPI*)(IDXGISurface*, IInspectable**);
using FnD3D11CreateDeviceForD3D12 = HRESULT(WINAPI*)(IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, IUnknown* const*, UINT, UINT, ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);
using FnD3D11On12CreateDevice = HRESULT(WINAPI*)(IUnknown*, UINT, const D3D_FEATURE_LEVEL*, UINT, IUnknown* const*, UINT, UINT, ID3D11Device**, ID3D11DeviceContext**, D3D_FEATURE_LEVEL*);
using FnD3DPerfBeginEvent = INT(WINAPI*)(DWORD, LPCWSTR);
using FnD3DPerfEndEvent = INT(WINAPI*)();
using FnD3DPerfGetStatus = DWORD(WINAPI*)();
using FnD3DPerfSetMarker = void(WINAPI*)(DWORD, LPCWSTR);
using FnEnableFeatureLevelUpgrade = HRESULT(WINAPI*)();
using FnOpenAdapter10 = HRESULT(WINAPI*)(void*);
using FnOpenAdapter10_2 = HRESULT(WINAPI*)(void*);

std::once_flag g_loadRealD3D11Once;
HMODULE g_realD3D11 = nullptr;

FnD3D11CreateDevice g_pD3D11CreateDevice = nullptr;
FnD3D11CreateDeviceAndSwapChain g_pD3D11CreateDeviceAndSwapChain = nullptr;
FnD3D11CoreCreateDevice g_pD3D11CoreCreateDevice = nullptr;
FnD3D11CoreCreateLayeredDevice g_pD3D11CoreCreateLayeredDevice = nullptr;
FnD3D11CoreGetLayeredDeviceSize g_pD3D11CoreGetLayeredDeviceSize = nullptr;
FnD3D11CoreRegisterLayers g_pD3D11CoreRegisterLayers = nullptr;
FnCreateDirect3D11DeviceFromDXGIDevice g_pCreateDirect3D11DeviceFromDXGIDevice = nullptr;
FnCreateDirect3D11SurfaceFromDXGISurface g_pCreateDirect3D11SurfaceFromDXGISurface = nullptr;
FnD3D11CreateDeviceForD3D12 g_pD3D11CreateDeviceForD3D12 = nullptr;
FnD3D11On12CreateDevice g_pD3D11On12CreateDevice = nullptr;
FnD3DPerfBeginEvent g_pD3DPerfBeginEvent = nullptr;
FnD3DPerfEndEvent g_pD3DPerfEndEvent = nullptr;
FnD3DPerfGetStatus g_pD3DPerfGetStatus = nullptr;
FnD3DPerfSetMarker g_pD3DPerfSetMarker = nullptr;
FnEnableFeatureLevelUpgrade g_pEnableFeatureLevelUpgrade = nullptr;
FnOpenAdapter10 g_pOpenAdapter10 = nullptr;
FnOpenAdapter10_2 g_pOpenAdapter10_2 = nullptr;

void EnsureRealD3D11Loaded() {
    std::call_once(g_loadRealD3D11Once, []() {
        wchar_t sysDir[MAX_PATH * 2]{};
        const UINT len = GetSystemDirectoryW(sysDir, static_cast<UINT>(std::size(sysDir)));
        if (len == 0 || len >= std::size(sysDir)) {
            return;
        }
        const std::filesystem::path dllPath = std::filesystem::path(sysDir) / L"d3d11.dll";
        g_realD3D11 = LoadLibraryW(dllPath.c_str());
        if (!g_realD3D11) {
            ru::log::Error("Failed to load system d3d11.dll from %s (err=%lu)", dllPath.string().c_str(), GetLastError());
            return;
        }

        g_pD3D11CreateDevice = reinterpret_cast<FnD3D11CreateDevice>(GetProcAddress(g_realD3D11, "D3D11CreateDevice"));
        g_pD3D11CreateDeviceAndSwapChain = reinterpret_cast<FnD3D11CreateDeviceAndSwapChain>(GetProcAddress(g_realD3D11, "D3D11CreateDeviceAndSwapChain"));
        g_pD3D11CoreCreateDevice = reinterpret_cast<FnD3D11CoreCreateDevice>(GetProcAddress(g_realD3D11, "D3D11CoreCreateDevice"));
        g_pD3D11CoreCreateLayeredDevice = reinterpret_cast<FnD3D11CoreCreateLayeredDevice>(GetProcAddress(g_realD3D11, "D3D11CoreCreateLayeredDevice"));
        g_pD3D11CoreGetLayeredDeviceSize = reinterpret_cast<FnD3D11CoreGetLayeredDeviceSize>(GetProcAddress(g_realD3D11, "D3D11CoreGetLayeredDeviceSize"));
        g_pD3D11CoreRegisterLayers = reinterpret_cast<FnD3D11CoreRegisterLayers>(GetProcAddress(g_realD3D11, "D3D11CoreRegisterLayers"));
        g_pCreateDirect3D11DeviceFromDXGIDevice = reinterpret_cast<FnCreateDirect3D11DeviceFromDXGIDevice>(GetProcAddress(g_realD3D11, "CreateDirect3D11DeviceFromDXGIDevice"));
        g_pCreateDirect3D11SurfaceFromDXGISurface = reinterpret_cast<FnCreateDirect3D11SurfaceFromDXGISurface>(GetProcAddress(g_realD3D11, "CreateDirect3D11SurfaceFromDXGISurface"));
        g_pD3D11CreateDeviceForD3D12 = reinterpret_cast<FnD3D11CreateDeviceForD3D12>(GetProcAddress(g_realD3D11, "D3D11CreateDeviceForD3D12"));
        g_pD3D11On12CreateDevice = reinterpret_cast<FnD3D11On12CreateDevice>(GetProcAddress(g_realD3D11, "D3D11On12CreateDevice"));
        g_pD3DPerfBeginEvent = reinterpret_cast<FnD3DPerfBeginEvent>(GetProcAddress(g_realD3D11, "D3DPerformance_BeginEvent"));
        g_pD3DPerfEndEvent = reinterpret_cast<FnD3DPerfEndEvent>(GetProcAddress(g_realD3D11, "D3DPerformance_EndEvent"));
        g_pD3DPerfGetStatus = reinterpret_cast<FnD3DPerfGetStatus>(GetProcAddress(g_realD3D11, "D3DPerformance_GetStatus"));
        g_pD3DPerfSetMarker = reinterpret_cast<FnD3DPerfSetMarker>(GetProcAddress(g_realD3D11, "D3DPerformance_SetMarker"));
        g_pEnableFeatureLevelUpgrade = reinterpret_cast<FnEnableFeatureLevelUpgrade>(GetProcAddress(g_realD3D11, "EnableFeatureLevelUpgrade"));
        g_pOpenAdapter10 = reinterpret_cast<FnOpenAdapter10>(GetProcAddress(g_realD3D11, "OpenAdapter10"));
        g_pOpenAdapter10_2 = reinterpret_cast<FnOpenAdapter10_2>(GetProcAddress(g_realD3D11, "OpenAdapter10_2"));
    });
}

} // namespace

extern "C" {

HRESULT WINAPI Proxy_D3D11CreateDevice(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext) {
    if (ru::loader::IsRivalsActiveForProcess()) {
        ru::engine::TriggerEngineReadyIfUnpacked();
    }
    EnsureRealD3D11Loaded();
    return g_pD3D11CreateDevice
        ? g_pD3D11CreateDevice(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, ppDevice, pFeatureLevel, ppImmediateContext)
        : E_FAIL;
}

HRESULT WINAPI Proxy_D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* pAdapter,
    D3D_DRIVER_TYPE DriverType,
    HMODULE Software,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    UINT SDKVersion,
    const DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
    IDXGISwapChain** ppSwapChain,
    ID3D11Device** ppDevice,
    D3D_FEATURE_LEVEL* pFeatureLevel,
    ID3D11DeviceContext** ppImmediateContext) {
    if (ru::loader::IsRivalsActiveForProcess()) {
        ru::engine::TriggerEngineReadyIfUnpacked();
    }
    EnsureRealD3D11Loaded();
    return g_pD3D11CreateDeviceAndSwapChain
        ? g_pD3D11CreateDeviceAndSwapChain(pAdapter, DriverType, Software, Flags, pFeatureLevels, FeatureLevels, SDKVersion, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext)
        : E_FAIL;
}

HRESULT WINAPI Proxy_D3D11CoreCreateDevice(
    IDXGIFactory* pFactory,
    IDXGIAdapter* pAdapter,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    ID3D11Device** ppDevice) {
    EnsureRealD3D11Loaded();
    return g_pD3D11CoreCreateDevice ? g_pD3D11CoreCreateDevice(pFactory, pAdapter, Flags, pFeatureLevels, FeatureLevels, ppDevice) : E_FAIL;
}

HRESULT WINAPI Proxy_D3D11CoreCreateLayeredDevice(
    const void* unknown0,
    DWORD unknown1,
    const void* unknown2,
    REFIID riid,
    void** ppvObj) {
    EnsureRealD3D11Loaded();
    return g_pD3D11CoreCreateLayeredDevice ? g_pD3D11CoreCreateLayeredDevice(unknown0, unknown1, unknown2, riid, ppvObj) : E_FAIL;
}

SIZE_T WINAPI Proxy_D3D11CoreGetLayeredDeviceSize(const void* unknown0, DWORD unknown1) {
    EnsureRealD3D11Loaded();
    return g_pD3D11CoreGetLayeredDeviceSize ? g_pD3D11CoreGetLayeredDeviceSize(unknown0, unknown1) : 0;
}

HRESULT WINAPI Proxy_D3D11CoreRegisterLayers(const void* unknown0, DWORD unknown1) {
    EnsureRealD3D11Loaded();
    return g_pD3D11CoreRegisterLayers ? g_pD3D11CoreRegisterLayers(unknown0, unknown1) : E_FAIL;
}

HRESULT WINAPI Proxy_CreateDirect3D11DeviceFromDXGIDevice(IDXGIDevice* dxgiDevice, IInspectable** graphicsDevice) {
    EnsureRealD3D11Loaded();
    return g_pCreateDirect3D11DeviceFromDXGIDevice ? g_pCreateDirect3D11DeviceFromDXGIDevice(dxgiDevice, graphicsDevice) : E_FAIL;
}

HRESULT WINAPI Proxy_CreateDirect3D11SurfaceFromDXGISurface(IDXGISurface* dxgiSurface, IInspectable** graphicsSurface) {
    EnsureRealD3D11Loaded();
    return g_pCreateDirect3D11SurfaceFromDXGISurface ? g_pCreateDirect3D11SurfaceFromDXGISurface(dxgiSurface, graphicsSurface) : E_FAIL;
}

HRESULT WINAPI Proxy_D3D11CreateDeviceForD3D12(
    IUnknown* pDevice,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    IUnknown* const* ppCommandQueues,
    UINT NumQueues,
    UINT NodeMask,
    ID3D11Device** ppD3D11Device,
    ID3D11DeviceContext** ppImmediateContext,
    D3D_FEATURE_LEVEL* pChosenFeatureLevel) {
    EnsureRealD3D11Loaded();
    return g_pD3D11CreateDeviceForD3D12
        ? g_pD3D11CreateDeviceForD3D12(pDevice, Flags, pFeatureLevels, FeatureLevels, ppCommandQueues, NumQueues, NodeMask, ppD3D11Device, ppImmediateContext, pChosenFeatureLevel)
        : E_FAIL;
}

HRESULT WINAPI Proxy_D3D11On12CreateDevice(
    IUnknown* pDevice,
    UINT Flags,
    const D3D_FEATURE_LEVEL* pFeatureLevels,
    UINT FeatureLevels,
    IUnknown* const* ppCommandQueues,
    UINT NumQueues,
    UINT NodeMask,
    ID3D11Device** ppD3D11Device,
    ID3D11DeviceContext** ppImmediateContext,
    D3D_FEATURE_LEVEL* pChosenFeatureLevel) {
    EnsureRealD3D11Loaded();
    return g_pD3D11On12CreateDevice
        ? g_pD3D11On12CreateDevice(pDevice, Flags, pFeatureLevels, FeatureLevels, ppCommandQueues, NumQueues, NodeMask, ppD3D11Device, ppImmediateContext, pChosenFeatureLevel)
        : E_FAIL;
}

INT WINAPI Proxy_D3DPerformance_BeginEvent(DWORD col, LPCWSTR wszName) {
    EnsureRealD3D11Loaded();
    return g_pD3DPerfBeginEvent ? g_pD3DPerfBeginEvent(col, wszName) : 0;
}

INT WINAPI Proxy_D3DPerformance_EndEvent() {
    EnsureRealD3D11Loaded();
    return g_pD3DPerfEndEvent ? g_pD3DPerfEndEvent() : 0;
}

DWORD WINAPI Proxy_D3DPerformance_GetStatus() {
    EnsureRealD3D11Loaded();
    return g_pD3DPerfGetStatus ? g_pD3DPerfGetStatus() : 0;
}

void WINAPI Proxy_D3DPerformance_SetMarker(DWORD col, LPCWSTR wszName) {
    EnsureRealD3D11Loaded();
    if (g_pD3DPerfSetMarker) {
        g_pD3DPerfSetMarker(col, wszName);
    }
}

HRESULT WINAPI Proxy_EnableFeatureLevelUpgrade() {
    EnsureRealD3D11Loaded();
    return g_pEnableFeatureLevelUpgrade ? g_pEnableFeatureLevelUpgrade() : E_FAIL;
}

HRESULT WINAPI Proxy_OpenAdapter10(void* pOpenAdapter) {
    EnsureRealD3D11Loaded();
    return g_pOpenAdapter10 ? g_pOpenAdapter10(pOpenAdapter) : E_FAIL;
}

HRESULT WINAPI Proxy_OpenAdapter10_2(void* pOpenAdapter) {
    EnsureRealD3D11Loaded();
    return g_pOpenAdapter10_2 ? g_pOpenAdapter10_2(pOpenAdapter) : E_FAIL;
}

} // extern "C"
