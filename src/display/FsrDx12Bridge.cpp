// SPDX-License-Identifier: MIT
#include "display/FsrDx12Bridge.h"
#include "display/D3d11Helpers.h"
#include "display/FsrPrepCommon.h"

#include "core/Config.h"
#include "core/HookTransaction.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "core/NoDestruct.h"
#include "core/RuntimeState.h"
#include "core/SehMemory.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <type_traits>

namespace ru::display {
namespace {

using ru::mem::SafeRelease;

// ============================================================================
// FidelityFX Public C API ABI & Struct Layouts
// ============================================================================

constexpr uint32_t kAmdVendorId    = 0x1002u;
constexpr uint32_t kAllocatorSlots = 3u;
constexpr uint64_t kMaxEnumVersions = 16u;

constexpr uint64_t kFfxApiCreateContextDescTypeBackendDx12 = 0x2ULL;
constexpr uint64_t kFfxApiQueryDescTypeGetVersions         = 4ULL;
constexpr uint64_t kFfxApiDescTypeOverrideVersion          = 5ULL;
constexpr uint64_t kFfxApiCreateContextDescTypeUpscale     = 0x10000ULL;
constexpr uint64_t kFfxApiDispatchDescTypeUpscale          = 0x10001ULL;
constexpr uint64_t kFfxApiQueryDescTypeGetJitterPhaseCount = 0x10004ULL;

constexpr uint32_t kFfxUpscaleEnableHighDynamicRange   = 1u << 0;
constexpr uint32_t kFfxUpscaleEnableAutoExposure       = 1u << 5;
constexpr uint32_t kFfxUpscaleEnableDebugChecking      = 1u << 7;
constexpr uint32_t kFfxUpscaleEnableDebugVisualization = 1u << 9;

constexpr uint32_t kFfxUpscaleFlagDrawDebugView = 1u << 0;

constexpr uint32_t kFfxResourceTypeTexture2D = 2u;

constexpr uint32_t kFfxSurfaceFormatR16G16B16A16Float = 4u;
constexpr uint32_t kFfxSurfaceFormatR11G11B10Float    = 16u;
constexpr uint32_t kFfxSurfaceFormatR16G16Float       = 18u;
constexpr uint32_t kFfxSurfaceFormatR32Float          = 28u;
constexpr uint32_t kFfxSurfaceFormatR8Unorm           = 25u;

constexpr uint32_t kFfxResourceStateUnorderedAccess = 1u << 1;
constexpr uint32_t kFfxResourceStateComputeRead     = 1u << 2;

struct FfxApiHeader {
    uint64_t      type  = 0ULL;
    FfxApiHeader* pNext = nullptr;
};

struct FfxQueryDescGetVersions {
    FfxApiHeader header{};
    uint64_t     createDescType = 0ULL;
    void*        device         = nullptr;
    uint64_t*    outputCount    = nullptr;
    uint64_t*    versionIds     = nullptr;
    const char** versionNames   = nullptr;
};
static_assert(sizeof(FfxQueryDescGetVersions) == 0x38, "FfxQueryDescGetVersions size mismatch");

struct FfxOverrideVersion {
    FfxApiHeader header{};
    uint64_t     versionId = 0ULL;
};
static_assert(sizeof(FfxOverrideVersion) == 0x18, "FfxOverrideVersion size mismatch");

struct FfxDimensions2D {
    uint32_t width  = 0u;
    uint32_t height = 0u;
};

struct FfxFloatCoords2D {
    float x = 0.0f;
    float y = 0.0f;
};

struct FfxCreateBackendDx12Desc {
    FfxApiHeader  header{};
    ID3D12Device* device = nullptr;
};

struct FfxCreateContextDescUpscale {
    FfxApiHeader    header{};
    uint32_t        flags = 0u;
    FfxDimensions2D maxRenderSize{};
    FfxDimensions2D maxUpscaleSize{};
    void*           fpMessage = nullptr;
};

struct FfxQueryDescUpscaleGetJitterPhaseCount {
    FfxApiHeader header{};
    uint32_t     renderWidth   = 0u;
    uint32_t     displayWidth  = 0u;
    int32_t*     outPhaseCount = nullptr;
};
static_assert(offsetof(FfxQueryDescUpscaleGetJitterPhaseCount, renderWidth) == 0x10,
              "FfxQueryDescUpscaleGetJitterPhaseCount renderWidth offset mismatch");
static_assert(offsetof(FfxQueryDescUpscaleGetJitterPhaseCount, displayWidth) == 0x14,
              "FfxQueryDescUpscaleGetJitterPhaseCount displayWidth offset mismatch");
static_assert(offsetof(FfxQueryDescUpscaleGetJitterPhaseCount, outPhaseCount) == 0x18,
              "FfxQueryDescUpscaleGetJitterPhaseCount outPhaseCount offset mismatch");
static_assert(sizeof(FfxQueryDescUpscaleGetJitterPhaseCount) == 0x20,
              "FfxQueryDescUpscaleGetJitterPhaseCount size mismatch");

struct FfxApiResourceDescription {
    uint32_t type     = 0u;
    uint32_t format   = 0u;
    uint32_t width    = 0u;
    uint32_t height   = 0u;
    uint32_t depth    = 0u;
    uint32_t mipCount = 0u;
    uint32_t flags    = 0u;
    uint32_t usage    = 0u;
};

struct FfxApiResource {
    void*                     resource = nullptr;
    FfxApiResourceDescription description{};
    uint32_t                  state = 0u;
    uint32_t                  pad   = 0u;
};
static_assert(sizeof(FfxApiResource) == 0x30, "FfxApiResource size mismatch");

struct FfxDispatchDescUpscale {
    FfxApiHeader     header{};
    void*            commandList = nullptr;
    FfxApiResource   color{};
    FfxApiResource   depth{};
    FfxApiResource   motionVectors{};
    FfxApiResource   exposure{};
    FfxApiResource   reactive{};
    FfxApiResource   transparencyAndComposition{};
    FfxApiResource   output{};
    FfxFloatCoords2D jitterOffset{};
    FfxFloatCoords2D motionVectorScale{};
    FfxDimensions2D  renderSize{};
    FfxDimensions2D  upscaleSize{};
    bool             enableSharpening = false;
    uint8_t          pad0[3]{};
    float            sharpness = 0.0f;
    float            frameTimeDelta = 16.6667f;
    float            preExposure = 1.0f;
    bool             reset = false;
    uint8_t          pad1[3]{};
    float            cameraNear = 0.1f;
    float            cameraFar = 1000.0f;
    float            cameraFovAngleVertical = 1.04719755f;
    float            viewSpaceToMetersFactor = 1.0f;
    uint32_t         flags = 0u;
    uint32_t         pad2 = 0u;
};
static_assert(sizeof(FfxDispatchDescUpscale) == 0x1B8, "FfxDispatchDescUpscale size mismatch");

using FnD3D12CreateDevice = HRESULT(WINAPI*)(
    IUnknown* pAdapter,
    D3D_FEATURE_LEVEL MinimumFeatureLevel,
    REFIID riid,
    void** ppDevice);

using FnFfxCreateContext  = uint32_t(__cdecl*)(void** context, FfxApiHeader* desc, const void* memCb);
using FnFfxDestroyContext = uint32_t(__cdecl*)(void** context, const void* memCb);
using FnFfxConfigure      = uint32_t(__cdecl*)(void** context, const FfxApiHeader* desc);
using FnFfxQuery          = uint32_t(__cdecl*)(void** context, FfxApiHeader* desc);
using FnFfxDispatch       = uint32_t(__cdecl*)(void** context, const FfxApiHeader* desc);

// ============================================================================
// Bridge State
// ============================================================================

struct SharedTexPair {
    ID3D11Texture2D*           d3d11Tex = nullptr;
    ID3D11ShaderResourceView*  d3d11Srv = nullptr;
    ID3D11UnorderedAccessView* d3d11Uav = nullptr;
    ID3D12Resource*            d3d12Res = nullptr;
};

struct ExternalSharedTexEntry {
    ID3D11Texture2D* d3d11Tex = nullptr;
    ID3D12Resource*  d3d12Res = nullptr;
    uint32_t         w        = 0u;
    uint32_t         h        = 0u;
    DXGI_FORMAT      fmt      = DXGI_FORMAT_UNKNOWN;
    bool             failed   = false;
};

struct FsrBridgeState {
    SRWLOCK lock = SRWLOCK_INIT;

    bool bridgeDead     = false;
    bool loggedActive   = false;
    bool loggedDeviceFail = false;

    HMODULE             hUpscalerDll     = nullptr;
    HMODULE             hD3d12Dll        = nullptr;
    HMODULE             hAmdxcffxDll     = nullptr;
    FnD3D12CreateDevice pfnD3d12Create   = nullptr;
    FnFfxCreateContext  pfnCreateContext = nullptr;
    FnFfxDestroyContext pfnDestroyContext = nullptr;
    FnFfxConfigure      pfnConfigure     = nullptr;
    FnFfxQuery          pfnQuery         = nullptr;
    FnFfxDispatch       pfnDispatch      = nullptr;

    void*               ffxContext           = nullptr;
    uint64_t            activeVersionId      = 0ULL;
    bool                contextHasDebugViz   = false;
    bool                contextHasDebugCheck = false;

    ID3D11Device*       d3d11Dev             = nullptr;
    ID3D11Device5*      d3d11Dev5            = nullptr;
    ID3D11Device*       cachedProbeD3d11Dev  = nullptr;
    ID3D12Device*       cachedProbeD3d12Dev  = nullptr;
    FsrPrepObjects      prep{};
    bool                useR11G11B10     = true;
    bool                colorFmtChecked  = false;
    bool                r11TestedForCtx  = false;

    ID3D12Device*              d3d12Dev     = nullptr;
    ID3D12CommandQueue*        d3d12Queue   = nullptr;
    ID3D12CommandAllocator*    d3d12Allocs[kAllocatorSlots]{};
    uint64_t                   allocFenceValues[kAllocatorSlots]{};
    uint32_t                   allocIndex   = 0u;
    ID3D12GraphicsCommandList* d3d12CmdList = nullptr;

    ID3D11Fence*        d3d11Fence       = nullptr;
    ID3D12Fence*        d3d12Fence       = nullptr;
    HANDLE              fenceEvent       = nullptr;
    uint64_t            fenceValue       = 0ULL;

    SharedTexPair          inColor{};
    SharedTexPair          inDepth{};
    SharedTexPair          inMv{};
    SharedTexPair          inReactive{};
    SharedTexPair          outColor{};
    ExternalSharedTexEntry extCache[4]{};
    uint32_t               extCacheCursor      = 0u;
    bool                   loggedZeroCopyMv    = false;
    bool                   loggedZeroCopyReact = false;
    bool                   loggedFusedStage24  = false;

    uint32_t            intW             = 0u;
    uint32_t            intH             = 0u;
    uint32_t            dspW             = 0u;
    uint32_t            dspH             = 0u;

    LARGE_INTEGER       qpcFreq{};
    LARGE_INTEGER       lastQpc{};
    bool                hasLastQpc       = false;
};

FsrDx12CapabilityReport MakeInitialCapabilityReport(const char* reason) noexcept {
    FsrDx12CapabilityReport r{};
    std::snprintf(r.fsr3.displayName, sizeof(r.fsr3.displayName), "FSR 3.1");
    std::snprintf(r.fsr4.displayName, sizeof(r.fsr4.displayName), "FSR 4");
    if (reason != nullptr) {
        _snprintf_s(r.reason, sizeof(r.reason), _TRUNCATE, "%s", reason);
    }
    return r;
}

static_assert(std::is_trivially_destructible_v<ru::NoDestruct<SafetyHookInline>>);
ru::NoDestruct<FsrBridgeState>          g_bridge{};
ru::NoDestruct<FsrDx12CapabilityReport> g_cachedCap{ MakeInitialCapabilityReport("Not probed") };
ru::NoDestruct<FsrDx12CapabilityReport> g_unprobedCap{ MakeInitialCapabilityReport("D3D11 device unavailable") };
std::atomic<bool>                       g_capProbed{false};
std::atomic<ID3D11Device*>              g_probedDevice{nullptr};
SRWLOCK                                 g_asyncProbeLock = SRWLOCK_INIT;
HANDLE                                  g_asyncProbeThread = nullptr;
HANDLE                                  g_asyncProbeDoneEvent = nullptr;
std::atomic<DWORD>                      g_asyncProbeThreadId{0u};
std::atomic<bool>                       g_asyncProbeInFlight{false};
std::atomic<bool>                       g_probeCompletionDirty{false};
std::atomic<bool>                       g_bridgeShuttingDown{false};
std::atomic<bool>                       g_fsr3Failed{false};
std::atomic<bool>                       g_fsr4Failed{false};
std::atomic<bool>                       g_bridgeFailed{false};
std::atomic<bool>                       g_fsrDebugViewActive{false};
std::atomic<uint32_t>                   g_ffxMsgCount{0u};

constexpr uint32_t kMaxFfxMessagesPerContext = 64u;

void __cdecl FfxDebugMessageCallback(uint32_t type, const wchar_t* message) noexcept {
    if (message == nullptr || message[0] == L'\0') {
        return;
    }
    const uint32_t count = g_ffxMsgCount.fetch_add(1u, std::memory_order_relaxed);
    if (count < kMaxFfxMessagesPerContext) {
        log::Debug("FsrDx12Bridge [FFX %s]: %ls", (type == 0u) ? "ERR" : "WARN", message);
    }
}

char                     g_fsr3LabelSlots[2][24] = { "FSR 3.1", "FSR 3.1" };
uint32_t                 g_fsr3LabelIdx          = 0u;
std::atomic<const char*> g_fsr3DisplayName{ g_fsr3LabelSlots[0] };

char                     g_fsr4LabelSlots[2][24] = { "FSR 4", "FSR 4" };
uint32_t                 g_fsr4LabelIdx          = 0u;
std::atomic<const char*> g_fsr4DisplayName{ g_fsr4LabelSlots[0] };

ru::NoDestruct<SafetyHookInline> g_amdxcVerifyHook{};
HMODULE                          g_amdxcVerifyHookedModule = nullptr;
std::atomic<bool>                g_bypassAmdxcSigCheck{false};
std::atomic<uint32_t>            g_activeVerifyCalls{0u};
ru::seh::FaultSite               g_amdxcScanFault{"FsrDx12Bridge::AmdxcPeScan"};

bool    g_dirsCached = false;
wchar_t g_exeDir[MAX_PATH * 4]{};
wchar_t g_scriptsDir[MAX_PATH * 4]{};
wchar_t g_selfDir[MAX_PATH * 4]{};

void AnchorFuncForModulePath() noexcept {}

void SetCapReason(FsrDx12CapabilityReport& report, const char* fmt, ...) noexcept {
    va_list args;
    va_start(args, fmt);
    _vsnprintf_s(report.reason, sizeof(report.reason), _TRUNCATE, fmt, args);
    va_end(args);
}

void FormatFsrVersionLabel(const char* providerName, const char* fallback, char (&outBuf)[24]) noexcept {
    if (providerName == nullptr) {
        std::snprintf(outBuf, sizeof(outBuf), "%s", fallback);
        return;
    }
    const char* p = providerName;
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    char ver[16]{};
    size_t n = 0u;
    bool hasDot = false;
    while (n + 1u < sizeof(ver) && ((*p >= '0' && *p <= '9') || *p == '.')) {
        if (*p == '.') {
            hasDot = true;
        }
        ver[n++] = *p++;
    }
    while (n > 0u && ver[n - 1u] == '.') {
        --n;
    }
    ver[n] = '\0';
    if (n == 0u || !hasDot) {
        std::snprintf(outBuf, sizeof(outBuf), "%s", fallback);
        return;
    }
    std::snprintf(outBuf, sizeof(outBuf), "FSR %s", ver);
}

void ParseVersionTuple(
    const char* versionName,
    uint64_t versionId,
    uint32_t& outMajor,
    uint32_t& outMinor,
    uint32_t& outPatch) noexcept {
    outMajor = 0u;
    outMinor = 0u;
    outPatch = 0u;
    if (versionName != nullptr) {
        const char* p = versionName;
        while (*p == ' ' || *p == '\t') {
            ++p;
        }
        uint32_t parts[3]{};
        size_t partCount = 0u;
        while (partCount < 3u && *p >= '0' && *p <= '9') {
            uint32_t val = 0u;
            while (*p >= '0' && *p <= '9') {
                val = val * 10u + static_cast<uint32_t>(*p - '0');
                ++p;
            }
            parts[partCount++] = val;
            if (*p == '.') {
                ++p;
            } else {
                break;
            }
        }
        if (partCount > 0u && parts[0] > 0u) {
            outMajor = parts[0];
            outMinor = parts[1];
            outPatch = parts[2];
            return;
        }
    }
    const uint64_t packed = versionId & 0x7FFFFFFFULL;
    outMajor = static_cast<uint32_t>(packed >> 22u);
    outMinor = static_cast<uint32_t>((packed >> 12u) & 0x3FFULL);
    outPatch = static_cast<uint32_t>(packed & 0xFFFULL);
}

bool IsNewerVersionTuple(
    uint32_t candMinor,
    uint32_t candPatch,
    uint64_t candId,
    bool hasBest,
    uint32_t bestMinor,
    uint32_t bestPatch,
    uint64_t bestId) noexcept {
    if (!hasBest) {
        return true;
    }
    if (candMinor != bestMinor) {
        return candMinor > bestMinor;
    }
    if (candPatch != bestPatch) {
        return candPatch > bestPatch;
    }
    return candId > bestId;
}

void PublishDisplayNameLocked(
    char (&slots)[2][24],
    uint32_t& idx,
    std::atomic<const char*>& atom,
    const char* label) noexcept {
    const uint32_t nextIdx = idx ^ 1u;
    std::snprintf(slots[nextIdx], sizeof(slots[nextIdx]), "%s", label);
    idx = nextIdx;
    atom.store(slots[nextIdx], std::memory_order_release);
}

// ============================================================================
// DLL Discovery & AMD Driver Signature-Check Bypass
// ============================================================================

const wchar_t* StripExtendedPathPrefix(const wchar_t* path) noexcept {
    if (path != nullptr && _wcsnicmp(path, L"\\\\?\\", 4) == 0 && _wcsnicmp(path, L"\\\\?\\UNC\\", 8) != 0) {
        return path + 4;
    }
    return path;
}

void NormalizeDirString(const wchar_t* input, wchar_t* outBuf, size_t outCap) noexcept {
    outBuf[0] = L'\0';
    if (input == nullptr || input[0] == L'\0' || outCap == 0u) {
        return;
    }
    wchar_t fullBuf[MAX_PATH * 4]{};
    const DWORD len = GetFullPathNameW(input, static_cast<DWORD>(_countof(fullBuf)), fullBuf, nullptr);
    const wchar_t* src = (len > 0u && len < _countof(fullBuf)) ? fullBuf : input;
    src = StripExtendedPathPrefix(src);
    wcsncpy_s(outBuf, outCap, src, _TRUNCATE);

    size_t outLen = wcslen(outBuf);
    while (outLen > 3u && (outBuf[outLen - 1u] == L'\\' || outBuf[outLen - 1u] == L'/')) {
        outBuf[--outLen] = L'\0';
    }
}

void CacheAllowedFfxDirsLocked() noexcept {
    if (g_dirsCached) {
        return;
    }
    g_dirsCached = true;

    wchar_t modBuf[MAX_PATH * 4]{};
    const DWORD exeLen = GetModuleFileNameW(nullptr, modBuf, static_cast<DWORD>(_countof(modBuf)));
    if (exeLen > 0u && exeLen < _countof(modBuf)) {
        wchar_t* lastSlash = wcsrchr(modBuf, L'\\');
        if (lastSlash != nullptr) {
            *lastSlash = L'\0';
            NormalizeDirString(modBuf, g_exeDir, _countof(g_exeDir));
            if (g_exeDir[0] != L'\0') {
                _snwprintf_s(g_scriptsDir, _countof(g_scriptsDir), _TRUNCATE, L"%ls\\Scripts", g_exeDir);
            }
        }
    }

    HMODULE selfMod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&AnchorFuncForModulePath),
            &selfMod) &&
        selfMod != nullptr) {
        const DWORD selfLen = GetModuleFileNameW(selfMod, modBuf, static_cast<DWORD>(_countof(modBuf)));
        if (selfLen > 0u && selfLen < _countof(modBuf)) {
            wchar_t* lastSlash = wcsrchr(modBuf, L'\\');
            if (lastSlash != nullptr) {
                *lastSlash = L'\0';
                NormalizeDirString(modBuf, g_selfDir, _countof(g_selfDir));
            }
        }
    }
}

bool IsGameDirFidelityFxDllPath(LPCWSTR filePath) noexcept {
    if (filePath == nullptr || filePath[0] == L'\0') {
        return false;
    }

    wchar_t fullBuf[MAX_PATH * 4]{};
    wchar_t* filePart = nullptr;
    const DWORD len = GetFullPathNameW(filePath, static_cast<DWORD>(_countof(fullBuf)), fullBuf, &filePart);
    if (len == 0u || len >= _countof(fullBuf) || filePart == nullptr) {
        return false;
    }

    const wchar_t* dirStart = StripExtendedPathPrefix(fullBuf);
    if (filePart <= dirStart) {
        return false;
    }

    const size_t nameLen = wcslen(filePart);
    constexpr size_t kPrefixLen = 15u; // "amd_fidelityfx_"
    constexpr size_t kSuffixLen = 4u;  // ".dll"
    if (nameLen <= kPrefixLen + kSuffixLen) {
        return false;
    }
    if (_wcsnicmp(filePart, L"amd_fidelityfx_", kPrefixLen) != 0 ||
        _wcsicmp(filePart + nameLen - kSuffixLen, L".dll") != 0) {
        return false;
    }

    size_t dirLen = static_cast<size_t>(filePart - dirStart);
    while (dirLen > 3u && (dirStart[dirLen - 1u] == L'\\' || dirStart[dirLen - 1u] == L'/')) {
        --dirLen;
    }

    wchar_t dirBuf[MAX_PATH * 4]{};
    if (dirLen == 0u || dirLen >= _countof(dirBuf)) {
        return false;
    }
    wmemcpy(dirBuf, dirStart, dirLen);
    dirBuf[dirLen] = L'\0';

    return (g_exeDir[0] != L'\0' && _wcsicmp(dirBuf, g_exeDir) == 0) ||
           (g_scriptsDir[0] != L'\0' && _wcsicmp(dirBuf, g_scriptsDir) == 0) ||
           (g_selfDir[0] != L'\0' && _wcsicmp(dirBuf, g_selfDir) == 0);
}

class ScopedAmdxcBypassArm {
public:
    ScopedAmdxcBypassArm() noexcept
        : m_prev(g_bypassAmdxcSigCheck.exchange(true, std::memory_order_acq_rel)) {}
    ~ScopedAmdxcBypassArm() noexcept {
        g_bypassAmdxcSigCheck.store(m_prev, std::memory_order_release);
    }
    ScopedAmdxcBypassArm(const ScopedAmdxcBypassArm&) = delete;
    ScopedAmdxcBypassArm& operator=(const ScopedAmdxcBypassArm&) = delete;

private:
    bool m_prev = false;
};

uint32_t __fastcall DetourVerifyFfxDll(LPCWSTR filePath) noexcept {
    ru::hooks::ScopedActiveCall<uint32_t> activeGuard(g_activeVerifyCalls);

    if (filePath != nullptr && filePath[0] != L'\0') {
        if (g_bypassAmdxcSigCheck.load(std::memory_order_acquire) ||
            IsGameDirFidelityFxDllPath(filePath)) {
            return 0u;
        }
    }

    if (g_amdxcVerifyHook) {
        return g_amdxcVerifyHook->call<uint32_t>(filePath);
    }
    return 1u;
}

bool ContainsAddress(const uintptr_t* list, size_t count, uintptr_t value) noexcept {
    for (size_t i = 0u; i < count; ++i) {
        if (list[i] == value) {
            return true;
        }
    }
    return false;
}

void AppendUniqueAddress(uintptr_t* list, size_t& count, size_t maxCount, uintptr_t value) noexcept {
    if (count < maxCount && !ContainsAddress(list, count, value)) {
        list[count++] = value;
    }
}

bool ResolveAmdxcVerifyValidator(HMODULE hMod, uintptr_t& outValidatorAddr) noexcept {
    outValidatorAddr = 0u;
    if (hMod == nullptr) {
        return false;
    }

    __try {
        const uintptr_t base = reinterpret_cast<uintptr_t>(hMod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE ||
            dos->e_lfanew < static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) ||
            dos->e_lfanew > 0x4000L) {
            return false;
        }

        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            return false;
        }

        const uint32_t imageSize = nt->OptionalHeader.SizeOfImage;
        if (imageSize <= nt->OptionalHeader.SizeOfHeaders) {
            return false;
        }

        const IMAGE_DATA_DIRECTORY& importDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (importDir.VirtualAddress == 0u ||
            importDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR) ||
            importDir.VirtualAddress >= imageSize ||
            importDir.Size > imageSize - importDir.VirtualAddress) {
            return false;
        }

        uintptr_t wvtIatSlot = 0u;
        uintptr_t cqoIatSlot = 0u;
        const uint32_t importEnd = importDir.VirtualAddress + importDir.Size;

        for (uint32_t descRva = importDir.VirtualAddress;
             descRva + sizeof(IMAGE_IMPORT_DESCRIPTOR) <= importEnd;
             descRva += static_cast<uint32_t>(sizeof(IMAGE_IMPORT_DESCRIPTOR))) {
            const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + descRva);
            if (desc->Name == 0u) {
                break;
            }
            if (desc->Name >= imageSize || desc->FirstThunk >= imageSize) {
                continue;
            }

            const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
            const bool isWintrust = (_stricmp(dllName, "WINTRUST.dll") == 0);
            const bool isCrypt32  = (_stricmp(dllName, "CRYPT32.dll") == 0);
            if (!isWintrust && !isCrypt32) {
                continue;
            }

            const uint32_t iltRva = (desc->OriginalFirstThunk != 0u) ? desc->OriginalFirstThunk : desc->FirstThunk;
            if (iltRva >= imageSize) {
                continue;
            }

            for (uint32_t idx = 0u; ; ++idx) {
                const uint32_t slotOff = idx * static_cast<uint32_t>(sizeof(uint64_t));
                if (iltRva + slotOff + sizeof(uint64_t) > imageSize ||
                    desc->FirstThunk + slotOff + sizeof(uint64_t) > imageSize) {
                    break;
                }
                const uint64_t thunkVal = *reinterpret_cast<const uint64_t*>(base + iltRva + slotOff);
                if (thunkVal == 0ULL) {
                    break;
                }
                if ((thunkVal & IMAGE_ORDINAL_FLAG64) != 0ULL) {
                    continue;
                }
                const uint64_t hintNameRva = thunkVal & 0x7FFFFFFFULL;
                if (hintNameRva + 3ULL >= imageSize) {
                    continue;
                }
                const char* fnName = reinterpret_cast<const char*>(base + hintNameRva + sizeof(WORD));
                const size_t maxFnLen = static_cast<size_t>(imageSize - (hintNameRva + sizeof(WORD)));
                if (strnlen(fnName, maxFnLen) >= maxFnLen) {
                    continue;
                }
                if (isWintrust && std::strcmp(fnName, "WinVerifyTrust") == 0) {
                    wvtIatSlot = base + desc->FirstThunk + slotOff;
                } else if (isCrypt32 && std::strcmp(fnName, "CryptQueryObject") == 0) {
                    cqoIatSlot = base + desc->FirstThunk + slotOff;
                }
            }
        }

        if (wvtIatSlot == 0u || cqoIatSlot == 0u) {
            return false;
        }

        constexpr size_t kMaxCalls = 32u;
        constexpr size_t kMaxThunks = 16u;
        uintptr_t wvtCalls[kMaxCalls]{};
        uintptr_t cqoCalls[kMaxCalls]{};
        uintptr_t wvtThunks[kMaxThunks]{};
        uintptr_t cqoThunks[kMaxThunks]{};
        size_t wvtCallCount = 0u;
        size_t cqoCallCount = 0u;
        size_t wvtThunkCount = 0u;
        size_t cqoThunkCount = 0u;

        const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
        const uint16_t numSections = nt->FileHeader.NumberOfSections;

        auto forEachExecSection = [&](uint32_t minSize, auto&& fn) noexcept {
            for (uint16_t s = 0u; s < numSections; ++s) {
                const IMAGE_SECTION_HEADER& sec = sections[s];
                if ((sec.Characteristics & (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE)) == 0u) {
                    continue;
                }
                const uint32_t secRva = sec.VirtualAddress;
                const uint32_t secSize = sec.Misc.VirtualSize;
                if (secRva >= imageSize || secSize < minSize || secSize > imageSize - secRva) {
                    continue;
                }
                fn(base + secRva, reinterpret_cast<const uint8_t*>(base + secRva), secSize);
            }
        };

        forEachExecSection(6u, [&](uintptr_t secBase, const uint8_t* code, uint32_t secSize) noexcept {
            for (uint32_t i = 0u; i + 6u <= secSize; ++i) {
                if (code[i] == 0xFFu && (code[i + 1u] == 0x15u || code[i + 1u] == 0x25u)) {
                    int32_t rel32 = 0;
                    std::memcpy(&rel32, code + i + 2u, sizeof(rel32));
                    const uintptr_t site = secBase + i;
                    const uintptr_t target = static_cast<uintptr_t>(
                        static_cast<intptr_t>(site + 6u) + static_cast<intptr_t>(rel32));
                    if (target == wvtIatSlot) {
                        if (code[i + 1u] == 0x15u) {
                            AppendUniqueAddress(wvtCalls, wvtCallCount, kMaxCalls, site);
                        } else {
                            AppendUniqueAddress(wvtThunks, wvtThunkCount, kMaxThunks, site);
                        }
                    } else if (target == cqoIatSlot) {
                        if (code[i + 1u] == 0x15u) {
                            AppendUniqueAddress(cqoCalls, cqoCallCount, kMaxCalls, site);
                        } else {
                            AppendUniqueAddress(cqoThunks, cqoThunkCount, kMaxThunks, site);
                        }
                    }
                }
            }
        });

        if (wvtThunkCount > 0u || cqoThunkCount > 0u) {
            forEachExecSection(5u, [&](uintptr_t secBase, const uint8_t* code, uint32_t secSize) noexcept {
                for (uint32_t i = 0u; i + 5u <= secSize; ++i) {
                    if (code[i] == 0xE8u) {
                        int32_t rel32 = 0;
                        std::memcpy(&rel32, code + i + 1u, sizeof(rel32));
                        const uintptr_t site = secBase + i;
                        const uintptr_t target = static_cast<uintptr_t>(
                            static_cast<intptr_t>(site + 5u) + static_cast<intptr_t>(rel32));
                        if (wvtThunkCount > 0u && ContainsAddress(wvtThunks, wvtThunkCount, target)) {
                            AppendUniqueAddress(wvtCalls, wvtCallCount, kMaxCalls, site);
                        }
                        if (cqoThunkCount > 0u && ContainsAddress(cqoThunks, cqoThunkCount, target)) {
                            AppendUniqueAddress(cqoCalls, cqoCallCount, kMaxCalls, site);
                        }
                    }
                }
            });
        }

        if (wvtCallCount == 0u || cqoCallCount == 0u) {
            return false;
        }

        uintptr_t matchedFn = 0u;
        for (size_t i = 0u; i < wvtCallCount; ++i) {
            DWORD64 imgBase = 0ULL;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(static_cast<DWORD64>(wvtCalls[i]), &imgBase, nullptr);
            if (rf == nullptr || imgBase != static_cast<DWORD64>(base)) {
                continue;
            }
            const uintptr_t fnBegin = base + rf->BeginAddress;
            const uintptr_t fnEnd = base + rf->EndAddress;
            if (fnEnd <= fnBegin || rf->EndAddress > imageSize) {
                continue;
            }

            bool hasCqoInBody = false;
            for (size_t j = 0u; j < cqoCallCount; ++j) {
                if (cqoCalls[j] >= fnBegin && cqoCalls[j] < fnEnd) {
                    hasCqoInBody = true;
                    break;
                }
            }
            if (!hasCqoInBody) {
                continue;
            }

            if (matchedFn != 0u && matchedFn != fnBegin) {
                return false;
            }
            matchedFn = fnBegin;
        }

        if (matchedFn == 0u) {
            return false;
        }

        outValidatorAddr = matchedFn;
        return true;
    } __except (ru::seh::RecordFaultFilter(g_amdxcScanFault, GetExceptionCode())) {
        outValidatorAddr = 0u;
        return false;
    }
}

void ResetAmdxcVerifyBypassLocked() noexcept {
    if (g_amdxcVerifyHook) {
        (void)g_amdxcVerifyHook->disable();
        (void)ru::hooks::DrainActiveCalls(g_activeVerifyCalls, 200);
        g_amdxcVerifyHook->reset();
    }
    g_amdxcVerifyHookedModule = nullptr;
}

bool EnsureAmdxcVerifyBypassLocked(HMODULE hAmdxcffx) noexcept {
    CacheAllowedFfxDirsLocked();
    if (hAmdxcffx == nullptr) {
        return false;
    }
    if (g_amdxcVerifyHook && g_amdxcVerifyHookedModule == hAmdxcffx) {
        return true;
    }
    if (g_amdxcVerifyHook && g_amdxcVerifyHookedModule != hAmdxcffx) {
        ResetAmdxcVerifyBypassLocked();
    }

    uintptr_t validatorAddr = 0u;
    if (!ResolveAmdxcVerifyValidator(hAmdxcffx, validatorAddr) || validatorAddr == 0u) {
        ru::seh::ReportFaultOnce(g_amdxcScanFault);
        log::Warn("FsrDx12Bridge: could not locate amdxcffx64.dll signature validator function.");
        return false;
    }

    auto res = safetyhook::InlineHook::create(
        reinterpret_cast<void*>(validatorAddr),
        reinterpret_cast<void*>(&DetourVerifyFfxDll),
        safetyhook::InlineHook::StartDisabled);
    if (!res) {
        log::Warn("FsrDx12Bridge: SafetyHookInline create failed for amdxcffx64.dll validator.");
        return false;
    }

    g_amdxcVerifyHook = std::move(*res);
    if (const auto enableRes = g_amdxcVerifyHook->enable(); !enableRes) {
        g_amdxcVerifyHook->reset();
        log::Warn("FsrDx12Bridge: SafetyHookInline enable failed for amdxcffx64.dll validator.");
        return false;
    }

    g_amdxcVerifyHookedModule = hAmdxcffx;
    const uintptr_t rva = validatorAddr - reinterpret_cast<uintptr_t>(hAmdxcffx);
    log::Info("FsrDx12Bridge: installed amdxcffx64.dll signature-check bypass at RVA 0x%llX.",
              static_cast<unsigned long long>(rva));
    return true;
}

std::filesystem::path GetModuleDirFromHandle(HMODULE mod) noexcept {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(mod, buf, static_cast<DWORD>(_countof(buf)));
    if (len == 0u || len >= _countof(buf)) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

HMODULE FindAndLoadFidelityFxDllLocked(const wchar_t* dllName) noexcept {
    if (dllName == nullptr || dllName[0] == L'\0') {
        return nullptr;
    }
    if (HMODULE existing = GetModuleHandleW(dllName)) {
        return existing;
    }

    const wchar_t* const dirs[3] = { g_exeDir, g_scriptsDir, g_selfDir };
    wchar_t cand[MAX_PATH * 4]{};
    for (const wchar_t* dir : dirs) {
        if (dir[0] == L'\0') {
            continue;
        }
        const int written = _snwprintf_s(cand, _countof(cand), _TRUNCATE, L"%ls\\%ls", dir, dllName);
        if (written <= 0) {
            continue;
        }
        const DWORD attrs = GetFileAttributesW(cand);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
            if (HMODULE loaded = LoadLibraryW(cand)) {
                return loaded;
            }
        }
    }
    return nullptr;
}

bool LoadFidelityFxApiLocked(FsrBridgeState& b, const char*& outErr) noexcept {
    if (b.pfnCreateContext != nullptr &&
        b.pfnDestroyContext != nullptr &&
        b.pfnConfigure != nullptr &&
        b.pfnQuery != nullptr &&
        b.pfnDispatch != nullptr) {
        return true;
    }

    CacheAllowedFfxDirsLocked();
    (void)FindAndLoadFidelityFxDllLocked(L"amd_fidelityfx_loader_dx12.dll");
    if (b.hUpscalerDll == nullptr) {
        b.hUpscalerDll = FindAndLoadFidelityFxDllLocked(L"amd_fidelityfx_upscaler_dx12.dll");
    }
    if (b.hUpscalerDll == nullptr) {
        outErr = "amd_fidelityfx_upscaler_dx12.dll not found";
        return false;
    }

    b.pfnCreateContext  = reinterpret_cast<FnFfxCreateContext>(GetProcAddress(b.hUpscalerDll, "ffxCreateContext"));
    b.pfnDestroyContext = reinterpret_cast<FnFfxDestroyContext>(GetProcAddress(b.hUpscalerDll, "ffxDestroyContext"));
    b.pfnConfigure      = reinterpret_cast<FnFfxConfigure>(GetProcAddress(b.hUpscalerDll, "ffxConfigure"));
    b.pfnQuery          = reinterpret_cast<FnFfxQuery>(GetProcAddress(b.hUpscalerDll, "ffxQuery"));
    b.pfnDispatch       = reinterpret_cast<FnFfxDispatch>(GetProcAddress(b.hUpscalerDll, "ffxDispatch"));

    if (b.pfnCreateContext == nullptr ||
        b.pfnDestroyContext == nullptr ||
        b.pfnConfigure == nullptr ||
        b.pfnQuery == nullptr ||
        b.pfnDispatch == nullptr) {
        b.pfnCreateContext  = nullptr;
        b.pfnDestroyContext = nullptr;
        b.pfnConfigure      = nullptr;
        b.pfnQuery          = nullptr;
        b.pfnDispatch       = nullptr;
        outErr = "amd_fidelityfx_upscaler_dx12.dll missing required ffx* exports";
        return false;
    }
    return true;
}

bool EnsureD3d12CreateLoadedLocked(FsrBridgeState& b) noexcept {
    if (b.pfnD3d12Create != nullptr) {
        return true;
    }
    if (b.hD3d12Dll == nullptr) {
        b.hD3d12Dll = LoadLibraryW(L"d3d12.dll");
    }
    if (b.hD3d12Dll != nullptr) {
        b.pfnD3d12Create = reinterpret_cast<FnD3D12CreateDevice>(
            GetProcAddress(b.hD3d12Dll, "D3D12CreateDevice"));
    }
    return b.pfnD3d12Create != nullptr;
}

void TryArmAmdDriverBypassIfAmdLocked(FsrBridgeState& b, uint32_t vendorId) noexcept {
    if (vendorId != kAmdVendorId) {
        return;
    }
    if (b.hAmdxcffxDll != nullptr) {
        (void)EnsureAmdxcVerifyBypassLocked(b.hAmdxcffxDll);
        return;
    }
    HMODULE hAmdxc = GetModuleHandleW(L"amdxc64.dll");
    if (hAmdxc == nullptr) {
        return;
    }
    const std::filesystem::path drvDir = GetModuleDirFromHandle(hAmdxc);
    if (drvDir.empty()) {
        return;
    }
    const std::filesystem::path ffxPath = drvDir / L"amdxcffx64.dll";
    b.hAmdxcffxDll = LoadLibraryW(ffxPath.c_str());
    if (b.hAmdxcffxDll != nullptr) {
        (void)EnsureAmdxcVerifyBypassLocked(b.hAmdxcffxDll);
    }
}

bool QueryDxgiAdapterForD3d11Device(
    ID3D11Device* d3d11Dev,
    DXGI_ADAPTER_DESC& outDesc,
    IDXGIAdapter*& outAdapter,
    IDXGIAdapter1*& outMatchedAdapter) noexcept {
    outAdapter = nullptr;
    outMatchedAdapter = nullptr;
    std::memset(&outDesc, 0, sizeof(outDesc));

    IDXGIDevice* dxgiDev = nullptr;
    if (FAILED(d3d11Dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev))) ||
        dxgiDev == nullptr) {
        return false;
    }
    const HRESULT hrAdapter = dxgiDev->GetAdapter(&outAdapter);
    dxgiDev->Release();
    if (FAILED(hrAdapter) || outAdapter == nullptr) {
        SafeRelease(outAdapter);
        return false;
    }
    if (FAILED(outAdapter->GetDesc(&outDesc))) {
        SafeRelease(outAdapter);
        return false;
    }

    IDXGIFactory4* dxgiFactory = nullptr;
    if (SUCCEEDED(outAdapter->GetParent(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&dxgiFactory))) &&
        dxgiFactory != nullptr) {
        (void)dxgiFactory->EnumAdapterByLuid(
            outDesc.AdapterLuid,
            __uuidof(IDXGIAdapter1),
            reinterpret_cast<void**>(&outMatchedAdapter));
        dxgiFactory->Release();
    }
    return true;
}

// ============================================================================
// Resource Helpers
// ============================================================================

bool WaitForD3d12FenceCpu(FsrBridgeState& b, uint64_t target) noexcept {
    if (target == 0ULL) {
        return true;
    }
    if (b.d3d12Fence == nullptr) {
        return false;
    }
    uint64_t completed = b.d3d12Fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
        return false;
    }
    if (completed >= target) {
        return true;
    }
    if (b.fenceEvent != nullptr) {
        if (SUCCEEDED(b.d3d12Fence->SetEventOnCompletion(target, b.fenceEvent))) {
            (void)WaitForSingleObject(b.fenceEvent, 2000u);
            completed = b.d3d12Fence->GetCompletedValue();
            return (completed != UINT64_MAX) && (completed >= target);
        }
    }
    for (uint32_t i = 0u; i < 2000u; ++i) {
        completed = b.d3d12Fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            return false;
        }
        if (completed >= target) {
            return true;
        }
        Sleep(1u);
    }
    return false;
}

void ReleaseSharedPair(SharedTexPair& p) noexcept {
    SafeRelease(p.d3d12Res);
    SafeRelease(p.d3d11Uav);
    SafeRelease(p.d3d11Srv);
    SafeRelease(p.d3d11Tex);
}

void DestroyFfxContextLocked(FsrBridgeState& b) noexcept {
    if (b.ffxContext != nullptr && b.pfnDestroyContext != nullptr) {
        (void)b.pfnDestroyContext(&b.ffxContext, nullptr);
    }
    b.ffxContext           = nullptr;
    b.activeVersionId      = 0ULL;
    b.contextHasDebugViz   = false;
    b.contextHasDebugCheck = false;
}

void ReleaseExternalSharedCacheLocked(FsrBridgeState& b) noexcept {
    for (auto& e : b.extCache) {
        SafeRelease(e.d3d12Res);
        SafeRelease(e.d3d11Tex);
        e = ExternalSharedTexEntry{};
    }
    b.extCacheCursor = 0u;
}

void ReleaseContextAndTexturesLocked(FsrBridgeState& b) noexcept {
    (void)WaitForD3d12FenceCpu(b, b.fenceValue);
    DestroyFfxContextLocked(b);
    ReleaseExternalSharedCacheLocked(b);
    ReleaseSharedPair(b.outColor);
    ReleaseSharedPair(b.inReactive);
    ReleaseSharedPair(b.inMv);
    ReleaseSharedPair(b.inDepth);
    ReleaseSharedPair(b.inColor);
    b.intW = 0u;
    b.intH = 0u;
    b.dspW = 0u;
    b.dspH = 0u;
}

void ReleaseAllDeviceObjectsLocked(FsrBridgeState& b) noexcept {
    ReleaseContextAndTexturesLocked(b);

    if (b.fenceEvent != nullptr) {
        CloseHandle(b.fenceEvent);
        b.fenceEvent = nullptr;
    }
    SafeRelease(b.d3d12Fence);
    SafeRelease(b.d3d11Fence);
    b.fenceValue = 0ULL;

    SafeRelease(b.d3d12CmdList);
    for (uint32_t i = 0u; i < kAllocatorSlots; ++i) {
        SafeRelease(b.d3d12Allocs[i]);
        b.allocFenceValues[i] = 0ULL;
    }
    b.allocIndex = 0u;
    SafeRelease(b.d3d12Queue);
    SafeRelease(b.d3d12Dev);

    b.prep.Release();
    SafeRelease(b.cachedProbeD3d12Dev);
    b.cachedProbeD3d11Dev = nullptr;
    SafeRelease(b.d3d11Dev5);
    SafeRelease(b.d3d11Dev);
    b.useR11G11B10       = true;
    b.colorFmtChecked    = false;
    b.r11TestedForCtx    = false;
    b.hasLastQpc         = false;
    b.loggedZeroCopyMv   = false;
    b.loggedZeroCopyReact = false;
    b.loggedFusedStage24 = false;
}

void PublishFsrSupportStateLocked() noexcept {
    const bool bridgeDead = g_bridgeFailed.load(std::memory_order_acquire);
    ru::state::SetFsr3Supported(
        !bridgeDead && g_cachedCap->fsr3.supported && !g_fsr3Failed.load(std::memory_order_acquire));
    ru::state::SetFsr4Supported(
        !bridgeDead && g_cachedCap->fsr4.supported && !g_fsr4Failed.load(std::memory_order_acquire));
}

void LatchBridgeFailureLocked(FsrBridgeState& b, const char* reason, HRESULT hr = S_OK) noexcept {
    ReleaseAllDeviceObjectsLocked(b);
    b.bridgeDead = true;
    g_bridgeFailed.store(true, std::memory_order_release);
    PublishFsrSupportStateLocked();
    if (!b.loggedDeviceFail) {
        b.loggedDeviceFail = true;
        if (hr != S_OK) {
            log::Error("FsrDx12Bridge: %s (hr=0x%08lX); disabling DX12 FSR bridge.",
                       reason, static_cast<unsigned long>(hr));
        } else {
            log::Error("FsrDx12Bridge: %s; disabling DX12 FSR bridge.", reason);
        }
    }
}

void LatchFamilyFailureLocked(FsrBridgeState& b, AntiAliasingMode mode, const char* reason, HRESULT hr = S_OK) noexcept {
    DestroyFfxContextLocked(b);
    if (mode == AntiAliasingMode::Fsr4) {
        g_fsr4Failed.store(true, std::memory_order_release);
    } else if (mode == AntiAliasingMode::Fsr3) {
        g_fsr3Failed.store(true, std::memory_order_release);
    }
    PublishFsrSupportStateLocked();
    if (hr != S_OK) {
        log::Error("FsrDx12Bridge: %s for %s (hr=0x%08lX); disabling this version.",
                   reason, GetFsrDisplayName(mode), static_cast<unsigned long>(hr));
    } else {
        log::Error("FsrDx12Bridge: %s for %s; disabling this version.",
                   reason, GetFsrDisplayName(mode));
    }
}

bool InitializeBridgeDeviceLocked(FsrBridgeState& b, ID3D11Device* d3d11Dev) noexcept {
    if (b.bridgeDead) {
        return false;
    }

    const char* errMsg = nullptr;
    if (!LoadFidelityFxApiLocked(b, errMsg)) {
        LatchBridgeFailureLocked(b, errMsg != nullptr ? errMsg : "FidelityFX DLL unavailable");
        return false;
    }

    IDXGIAdapter* dxgiAdapter = nullptr;
    IDXGIAdapter1* matchedAdapter = nullptr;
    DXGI_ADAPTER_DESC adapterDesc{};
    if (!QueryDxgiAdapterForD3d11Device(d3d11Dev, adapterDesc, dxgiAdapter, matchedAdapter)) {
        LatchBridgeFailureLocked(b, "DXGI adapter query failed");
        return false;
    }

    auto failWithAdapters = [&](const char* reason, HRESULT hr = S_OK) noexcept -> bool {
        SafeRelease(matchedAdapter);
        SafeRelease(dxgiAdapter);
        LatchBridgeFailureLocked(b, reason, hr);
        return false;
    };

    if (b.cachedProbeD3d12Dev != nullptr && b.cachedProbeD3d11Dev == d3d11Dev) {
        b.d3d12Dev            = b.cachedProbeD3d12Dev;
        b.cachedProbeD3d12Dev = nullptr;
        b.cachedProbeD3d11Dev = nullptr;
        SafeRelease(matchedAdapter);
        SafeRelease(dxgiAdapter);
    } else {
        SafeRelease(b.cachedProbeD3d12Dev);
        b.cachedProbeD3d11Dev = nullptr;

        if (!EnsureD3d12CreateLoadedLocked(b)) {
            return failWithAdapters("d3d12.dll or D3D12CreateDevice unavailable");
        }

        IUnknown* adapterForCreate = (matchedAdapter != nullptr)
            ? static_cast<IUnknown*>(matchedAdapter)
            : static_cast<IUnknown*>(dxgiAdapter);

        HRESULT hrCreate = b.pfnD3d12Create(
            adapterForCreate,
            D3D_FEATURE_LEVEL_12_0,
            __uuidof(ID3D12Device),
            reinterpret_cast<void**>(&b.d3d12Dev));
        SafeRelease(matchedAdapter);
        SafeRelease(dxgiAdapter);
        if (FAILED(hrCreate) || b.d3d12Dev == nullptr) {
            LatchBridgeFailureLocked(b, "D3D12CreateDevice failed", hrCreate);
            return false;
        }
    }

    TryArmAmdDriverBypassIfAmdLocked(b, adapterDesc.VendorId);

    HRESULT hr = d3d11Dev->QueryInterface(__uuidof(ID3D11Device5), reinterpret_cast<void**>(&b.d3d11Dev5));
    if (FAILED(hr) || b.d3d11Dev5 == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D11Device5 unavailable", hr);
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = b.d3d12Dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&b.d3d12Queue));
    if (FAILED(hr) || b.d3d12Queue == nullptr) {
        LatchBridgeFailureLocked(b, "CreateCommandQueue failed", hr);
        return false;
    }

    for (uint32_t i = 0u; i < kAllocatorSlots; ++i) {
        hr = b.d3d12Dev->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT,
            __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(&b.d3d12Allocs[i]));
        if (FAILED(hr) || b.d3d12Allocs[i] == nullptr) {
            LatchBridgeFailureLocked(b, "CreateCommandAllocator failed", hr);
            return false;
        }
        b.allocFenceValues[i] = 0ULL;
    }
    b.allocIndex = 0u;

    hr = b.d3d12Dev->CreateCommandList(
        0u,
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        b.d3d12Allocs[0],
        nullptr,
        __uuidof(ID3D12GraphicsCommandList),
        reinterpret_cast<void**>(&b.d3d12CmdList));
    if (FAILED(hr) || b.d3d12CmdList == nullptr) {
        LatchBridgeFailureLocked(b, "CreateCommandList failed", hr);
        return false;
    }
    (void)b.d3d12CmdList->Close();

    b.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (b.fenceEvent == nullptr) {
        LatchBridgeFailureLocked(b, "CreateEventW failed");
        return false;
    }

    hr = b.d3d11Dev5->CreateFence(0ULL, D3D11_FENCE_FLAG_SHARED,
                                  __uuidof(ID3D11Fence), reinterpret_cast<void**>(&b.d3d11Fence));
    if (FAILED(hr) || b.d3d11Fence == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D11Device5::CreateFence(SHARED) failed", hr);
        return false;
    }

    HANDLE fenceHandle = nullptr;
    hr = b.d3d11Fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle);
    if (FAILED(hr) || fenceHandle == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D11Fence::CreateSharedHandle failed", hr);
        return false;
    }

    hr = b.d3d12Dev->OpenSharedHandle(fenceHandle, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&b.d3d12Fence));
    CloseHandle(fenceHandle);
    if (FAILED(hr) || b.d3d12Fence == nullptr) {
        LatchBridgeFailureLocked(b, "ID3D12Device::OpenSharedHandle(Fence) failed", hr);
        return false;
    }

    b.colorFmtChecked = true;
    b.useR11G11B10 = false;
    UINT fmtSupport = 0u;
    if (SUCCEEDED(d3d11Dev->CheckFormatSupport(DXGI_FORMAT_R11G11B10_FLOAT, &fmtSupport))) {
        constexpr UINT kReqFlags =
            D3D11_FORMAT_SUPPORT_TEXTURE2D |
            D3D11_FORMAT_SUPPORT_SHADER_SAMPLE |
            D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
        if ((fmtSupport & kReqFlags) == kReqFlags) {
            b.useR11G11B10 = true;
        }
    }

    d3d11Dev->AddRef();
    b.d3d11Dev   = d3d11Dev;
    b.fenceValue = 0ULL;
    QueryPerformanceFrequency(&b.qpcFreq);

    if (!b.loggedActive) {
        b.loggedActive = true;
        log::Info("FsrDx12Bridge: initialized D3D11/D3D12 interop bridge on %ls (vendor=0x%04X, colorFmt=%s).",
                  adapterDesc.Description, adapterDesc.VendorId,
                  b.useR11G11B10 ? "R11G11B10_FLOAT" : "RGBA16F");
    }
    return true;
}

bool CreateSharedTexPair(
    ID3D11Device* d3d11Dev,
    ID3D12Device* d3d12Dev,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT fmt,
    UINT bindFlags,
    bool createUav,
    bool createSrv,
    SharedTexPair& out) noexcept {
    D3D11_TEXTURE2D_DESC td{};
    td.Width            = width;
    td.Height           = height;
    td.MipLevels        = 1u;
    td.ArraySize        = 1u;
    td.Format           = fmt;
    td.SampleDesc.Count = 1u;
    td.Usage            = D3D11_USAGE_DEFAULT;
    td.BindFlags        = bindFlags;
    td.MiscFlags        = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

    if (FAILED(d3d11Dev->CreateTexture2D(&td, nullptr, &out.d3d11Tex)) || out.d3d11Tex == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }
    if (createSrv) {
        if (FAILED(d3d11Dev->CreateShaderResourceView(out.d3d11Tex, nullptr, &out.d3d11Srv)) || out.d3d11Srv == nullptr) {
            ReleaseSharedPair(out);
            return false;
        }
    }
    if (createUav) {
        if (FAILED(d3d11Dev->CreateUnorderedAccessView(out.d3d11Tex, nullptr, &out.d3d11Uav)) || out.d3d11Uav == nullptr) {
            ReleaseSharedPair(out);
            return false;
        }
    }

    IDXGIResource1* dxgiRes = nullptr;
    if (FAILED(out.d3d11Tex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&dxgiRes))) ||
        dxgiRes == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }

    HANDLE sharedHandle = nullptr;
    const HRESULT hrHandle = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    dxgiRes->Release();
    if (FAILED(hrHandle) || sharedHandle == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }

    const HRESULT hrOpen = d3d12Dev->OpenSharedHandle(sharedHandle, __uuidof(ID3D12Resource),
                                                      reinterpret_cast<void**>(&out.d3d12Res));
    CloseHandle(sharedHandle);
    if (FAILED(hrOpen) || out.d3d12Res == nullptr) {
        ReleaseSharedPair(out);
        return false;
    }
    return true;
}

ID3D12Resource* TryOpenExternalSharedD3d12Locked(
    FsrBridgeState&           b,
    ID3D11ShaderResourceView* srv,
    uint32_t                  expectedW,
    uint32_t                  expectedH,
    DXGI_FORMAT               expectedFmt) noexcept {
    if (srv == nullptr || b.d3d12Dev == nullptr) {
        return nullptr;
    }

    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (res == nullptr) {
        return nullptr;
    }

    ID3D11Texture2D* tex = nullptr;
    const HRESULT hrQi = res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
    res->Release();
    if (FAILED(hrQi) || tex == nullptr) {
        return nullptr;
    }

    for (const auto& e : b.extCache) {
        if (e.d3d11Tex == tex && e.w == expectedW && e.h == expectedH && e.fmt == expectedFmt) {
            tex->Release();
            return e.failed ? nullptr : e.d3d12Res;
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    const bool shareable =
        (td.Width == expectedW) &&
        (td.Height == expectedH) &&
        (td.Format == expectedFmt) &&
        ((td.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE) != 0u);

    uint32_t slot = 0u;
    bool foundEmpty = false;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (b.extCache[i].d3d11Tex == nullptr) {
            slot = i;
            foundEmpty = true;
            break;
        }
    }
    if (!foundEmpty) {
        slot = b.extCacheCursor & 3u;
        b.extCacheCursor = (slot + 1u) & 3u;
        if (b.extCache[slot].d3d12Res != nullptr) {
            (void)WaitForD3d12FenceCpu(b, b.fenceValue);
        }
        SafeRelease(b.extCache[slot].d3d12Res);
        SafeRelease(b.extCache[slot].d3d11Tex);
    }

    ExternalSharedTexEntry& entry = b.extCache[slot];
    entry = ExternalSharedTexEntry{};
    entry.d3d11Tex = tex;
    entry.w        = expectedW;
    entry.h        = expectedH;
    entry.fmt      = expectedFmt;
    entry.failed   = true;

    if (!shareable) {
        return nullptr;
    }

    IDXGIResource1* dxgiRes = nullptr;
    if (FAILED(tex->QueryInterface(__uuidof(IDXGIResource1), reinterpret_cast<void**>(&dxgiRes))) ||
        dxgiRes == nullptr) {
        return nullptr;
    }

    HANDLE sharedHandle = nullptr;
    const HRESULT hrHandle = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    dxgiRes->Release();
    if (FAILED(hrHandle) || sharedHandle == nullptr) {
        return nullptr;
    }

    ID3D12Resource* d3d12Res = nullptr;
    const HRESULT hrOpen = b.d3d12Dev->OpenSharedHandle(
        sharedHandle, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&d3d12Res));
    CloseHandle(sharedHandle);
    if (FAILED(hrOpen) || d3d12Res == nullptr) {
        return nullptr;
    }

    entry.d3d12Res = d3d12Res;
    entry.failed   = false;
    return d3d12Res;
}

bool EnsureContextAndResourcesLocked(
    FsrBridgeState& b,
    AntiAliasingMode mode,
    uint64_t targetVersionId,
    uint32_t intW,
    uint32_t intH,
    uint32_t dspW,
    uint32_t dspH,
    bool wantDebugViz,
    bool wantDebugCheck,
    bool& outSwitchedContext) noexcept {
    outSwitchedContext = false;
    if (b.ffxContext != nullptr &&
        b.activeVersionId == targetVersionId &&
        b.intW == intW && b.intH == intH &&
        b.dspW == dspW && b.dspH == dspH &&
        b.contextHasDebugViz == wantDebugViz &&
        b.contextHasDebugCheck == wantDebugCheck &&
        b.outColor.d3d11Srv != nullptr) {
        return true;
    }

    outSwitchedContext = true;
    const DXGI_FORMAT colorDxgiFmt = b.useR11G11B10
        ? DXGI_FORMAT_R11G11B10_FLOAT
        : DXGI_FORMAT_R16G16B16A16_FLOAT;

    D3D11_TEXTURE2D_DESC existingColorDesc{};
    const bool colorFmtMatches =
        (b.inColor.d3d11Tex != nullptr) &&
        QueryTexture2DDesc(b.inColor.d3d11Tex, existingColorDesc) &&
        (existingColorDesc.Format == colorDxgiFmt);

    const bool dimsMatch =
        (b.intW == intW && b.intH == intH &&
         b.dspW == dspW && b.dspH == dspH &&
         colorFmtMatches &&
         b.inColor.d3d12Res != nullptr &&
         b.inDepth.d3d12Res != nullptr &&
         b.outColor.d3d11Srv != nullptr &&
         b.outColor.d3d12Res != nullptr);

    if (!dimsMatch) {
        ReleaseContextAndTexturesLocked(b);

        const DXGI_FORMAT allocColorFmt = b.useR11G11B10
            ? DXGI_FORMAT_R11G11B10_FLOAT
            : DXGI_FORMAT_R16G16B16A16_FLOAT;

        const UINT inBind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        bool colorOk =
            CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, intW, intH, allocColorFmt, inBind, true, false, b.inColor) &&
            CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, dspW, dspH, allocColorFmt, inBind, false, true, b.outColor);
        if (!colorOk && b.useR11G11B10) {
            ReleaseSharedPair(b.outColor);
            ReleaseSharedPair(b.inColor);
            b.useR11G11B10 = false;
            log::Warn("FsrDx12Bridge: R11G11B10_FLOAT shared texture creation failed; falling back to RGBA16F.");
            colorOk =
                CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, intW, intH, DXGI_FORMAT_R16G16B16A16_FLOAT, inBind, true, false, b.inColor) &&
                CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, dspW, dspH, DXGI_FORMAT_R16G16B16A16_FLOAT, inBind, false, true, b.outColor);
        }

        if (!colorOk ||
            !CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, intW, intH, DXGI_FORMAT_R32_FLOAT, inBind, true, false, b.inDepth)) {
            LatchBridgeFailureLocked(b, "shared D3D11/D3D12 texture allocation failed");
            return false;
        }
    } else {
        (void)WaitForD3d12FenceCpu(b, b.fenceValue);
        DestroyFfxContextLocked(b);
    }

    FfxCreateBackendDx12Desc backendDesc{};
    backendDesc.header.type  = kFfxApiCreateContextDescTypeBackendDx12;
    backendDesc.header.pNext = nullptr;
    backendDesc.device       = b.d3d12Dev;

    FfxOverrideVersion overrideVer{};
    overrideVer.header.type  = kFfxApiDescTypeOverrideVersion;
    overrideVer.header.pNext = &backendDesc.header;
    overrideVer.versionId    = targetVersionId;

    uint32_t createFlags = kFfxUpscaleEnableHighDynamicRange | kFfxUpscaleEnableAutoExposure;
    if (wantDebugCheck) {
        createFlags |= kFfxUpscaleEnableDebugChecking;
    }
    if (wantDebugViz) {
        createFlags |= kFfxUpscaleEnableDebugVisualization;
    }

    g_ffxMsgCount.store(0u, std::memory_order_release);

    FfxCreateContextDescUpscale createDesc{};
    createDesc.header.type           = kFfxApiCreateContextDescTypeUpscale;
    createDesc.header.pNext          = &overrideVer.header;
    createDesc.flags                 = createFlags;
    createDesc.maxRenderSize.width   = intW;
    createDesc.maxRenderSize.height  = intH;
    createDesc.maxUpscaleSize.width  = dspW;
    createDesc.maxUpscaleSize.height = dspH;
    createDesc.fpMessage             = wantDebugCheck ? reinterpret_cast<void*>(&FfxDebugMessageCallback) : nullptr;

    uint32_t rc = 0u;
    {
        ScopedAmdxcBypassArm bypassArm{};
        rc = b.pfnCreateContext(&b.ffxContext, &createDesc.header, nullptr);
    }
    if (rc != 0u || b.ffxContext == nullptr) {
        LatchFamilyFailureLocked(b, mode, "ffxCreateContext failed", static_cast<HRESULT>(rc));
        return false;
    }

    b.activeVersionId      = targetVersionId;
    b.intW                 = intW;
    b.intH                 = intH;
    b.dspW                 = dspW;
    b.dspH                 = dspH;
    b.contextHasDebugViz   = wantDebugViz;
    b.contextHasDebugCheck = wantDebugCheck;
    b.r11TestedForCtx      = !b.useR11G11B10;

    log::Info("FsrDx12Bridge: created %s context (id=0x%llX, %ux%u -> %ux%u, fmt=%s, dbgCheck=%d, dbgViz=%d).",
              GetFsrDisplayName(mode),
              static_cast<unsigned long long>(targetVersionId),
              intW, intH, dspW, dspH,
              b.useR11G11B10 ? "R11G11B10_FLOAT" : "RGBA16F",
              wantDebugCheck ? 1 : 0,
              wantDebugViz ? 1 : 0);
    return true;
}

FfxApiResource MakeFfxResource(
    ID3D12Resource* res,
    uint32_t ffxFormat,
    uint32_t w,
    uint32_t h,
    uint32_t state) noexcept {
    FfxApiResource r{};
    r.resource             = res;
    r.description.type     = kFfxResourceTypeTexture2D;
    r.description.format   = ffxFormat;
    r.description.width    = w;
    r.description.height   = h;
    r.description.depth    = 1u;
    r.description.mipCount = 1u;
    r.state                = state;
    return r;
}

D3D12_RESOURCE_BARRIER MakeTransitionBarrier(
    ID3D12Resource* res,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource   = res;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter  = after;
    return barrier;
}

void TransitionSharedInputs(
    FsrBridgeState& b,
    ID3D12Resource* mvRes,
    ID3D12Resource* reactRes,
    bool            toShaderUse) noexcept {
    const D3D12_RESOURCE_STATES inBefore = toShaderUse
        ? D3D12_RESOURCE_STATE_COMMON
        : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES inAfter = toShaderUse
        ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        : D3D12_RESOURCE_STATE_COMMON;
    const D3D12_RESOURCE_STATES outBefore = toShaderUse
        ? D3D12_RESOURCE_STATE_COMMON
        : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES outAfter = toShaderUse
        ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
        : D3D12_RESOURCE_STATE_COMMON;

    D3D12_RESOURCE_BARRIER barriers[5]{};
    UINT count = 0u;
    barriers[count++] = MakeTransitionBarrier(b.inColor.d3d12Res, inBefore, inAfter);
    barriers[count++] = MakeTransitionBarrier(b.inDepth.d3d12Res, inBefore, inAfter);
    if (mvRes != nullptr) {
        barriers[count++] = MakeTransitionBarrier(mvRes, inBefore, inAfter);
    }
    if (reactRes != nullptr) {
        barriers[count++] = MakeTransitionBarrier(reactRes, inBefore, inAfter);
    }
    barriers[count++] = MakeTransitionBarrier(b.outColor.d3d12Res, outBefore, outAfter);
    b.d3d12CmdList->ResourceBarrier(count, barriers);
}

uint64_t GetVersionIdForModeLocked(AntiAliasingMode mode) noexcept {
    if (mode == AntiAliasingMode::Fsr3 && g_cachedCap->fsr3.supported) {
        return g_cachedCap->fsr3.versionId;
    }
    if (mode == AntiAliasingMode::Fsr4 && g_cachedCap->fsr4.supported) {
        return g_cachedCap->fsr4.versionId;
    }
    return 0ULL;
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

void WaitForPendingAsyncProbe(DWORD timeoutMs) noexcept {
    if (!g_asyncProbeInFlight.load(std::memory_order_acquire)) {
        return;
    }
    if (GetCurrentThreadId() == g_asyncProbeThreadId.load(std::memory_order_acquire)) {
        return;
    }
    HANDLE ev = nullptr;
    AcquireSRWLockShared(&g_asyncProbeLock);
    ev = g_asyncProbeDoneEvent;
    ReleaseSRWLockShared(&g_asyncProbeLock);
    if (ev != nullptr) {
        (void)WaitForSingleObject(ev, timeoutMs);
    }
}

const FsrDx12CapabilityReport& ProbeFsrDx12SupportImpl(ID3D11Device* dx11Device) noexcept {
    if (dx11Device == nullptr) {
        return *g_unprobedCap;
    }

    if (g_capProbed.load(std::memory_order_acquire) &&
        g_probedDevice.load(std::memory_order_acquire) == dx11Device) {
        return *g_cachedCap;
    }

    AcquireSRWLockExclusive(&g_bridge->lock);
    if (g_capProbed.load(std::memory_order_relaxed) &&
        g_probedDevice.load(std::memory_order_relaxed) == dx11Device) {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return *g_cachedCap;
    }

    FsrBridgeState& b = *g_bridge;
    FsrDx12CapabilityReport report = MakeInitialCapabilityReport("No supported FSR version found");

    IDXGIAdapter* dxgiAdapter = nullptr;
    IDXGIAdapter1* matchedAdapter = nullptr;
    DXGI_ADAPTER_DESC adapterDesc{};
    const char* errMsg = nullptr;

    if (!QueryDxgiAdapterForD3d11Device(dx11Device, adapterDesc, dxgiAdapter, matchedAdapter)) {
        SetCapReason(report, "DXGI adapter query failed");
    } else if (!LoadFidelityFxApiLocked(b, errMsg)) {
        SetCapReason(report, "%s", errMsg != nullptr ? errMsg : "amd_fidelityfx_upscaler_dx12.dll unavailable");
    } else {
        report.hasUpscalerDll = true;

        ID3D12Device* probeD3d12Dev = nullptr;
        bool ownsProbeDev = false;
        if (b.d3d11Dev == dx11Device && b.d3d12Dev != nullptr) {
            probeD3d12Dev = b.d3d12Dev;
        } else if (b.cachedProbeD3d12Dev != nullptr && b.cachedProbeD3d11Dev == dx11Device) {
            probeD3d12Dev = b.cachedProbeD3d12Dev;
        } else if (EnsureD3d12CreateLoadedLocked(b)) {
            IUnknown* adapterForCreate = (matchedAdapter != nullptr)
                ? static_cast<IUnknown*>(matchedAdapter)
                : static_cast<IUnknown*>(dxgiAdapter);
            if (SUCCEEDED(b.pfnD3d12Create(
                    adapterForCreate,
                    D3D_FEATURE_LEVEL_12_0,
                    __uuidof(ID3D12Device),
                    reinterpret_cast<void**>(&probeD3d12Dev))) &&
                probeD3d12Dev != nullptr) {
                ownsProbeDev = true;
            } else {
                SafeRelease(probeD3d12Dev);
            }
        }

        if (probeD3d12Dev == nullptr) {
            SetCapReason(report, "D3D12CreateDevice failed");
        } else {
            report.hasDx12Device = true;
            TryArmAmdDriverBypassIfAmdLocked(b, adapterDesc.VendorId);

            uint64_t count = 0u;
            FfxQueryDescGetVersions qCount{};
            qCount.header.type    = kFfxApiQueryDescTypeGetVersions;
            qCount.header.pNext   = nullptr;
            qCount.createDescType = kFfxApiCreateContextDescTypeUpscale;
            qCount.device         = probeD3d12Dev;
            qCount.outputCount    = &count;
            qCount.versionIds     = nullptr;
            qCount.versionNames   = nullptr;

            uint32_t rcCount = 1u;
            {
                ScopedAmdxcBypassArm bypassArm{};
                rcCount = b.pfnQuery(nullptr, &qCount.header);
            }

            if (rcCount != 0u || count == 0u) {
                SetCapReason(report, "ffxQuery(GET_VERSIONS) returned rc=%u count=%llu",
                             rcCount, static_cast<unsigned long long>(count));
            } else {
                uint64_t queryCap = std::min<uint64_t>(count, kMaxEnumVersions);
                uint64_t versionIds[kMaxEnumVersions]{};
                const char* versionNames[kMaxEnumVersions]{};

                FfxQueryDescGetVersions qList{};
                qList.header.type    = kFfxApiQueryDescTypeGetVersions;
                qList.header.pNext   = nullptr;
                qList.createDescType = kFfxApiCreateContextDescTypeUpscale;
                qList.device         = probeD3d12Dev;
                qList.outputCount    = &queryCap;
                qList.versionIds     = versionIds;
                qList.versionNames   = versionNames;

                uint32_t rcList = 1u;
                {
                    ScopedAmdxcBypassArm bypassArm{};
                    rcList = b.pfnQuery(nullptr, &qList.header);
                }

                if (rcList != 0u || queryCap == 0u) {
                    SetCapReason(report, "ffxQuery(GET_VERSIONS list) failed (rc=%u)", rcList);
                } else {
                    uint32_t bestFsr3Minor = 0u;
                    uint32_t bestFsr3Patch = 0u;
                    uint32_t bestFsr4Minor = 0u;
                    uint32_t bestFsr4Patch = 0u;

                    for (uint64_t i = 0u; i < queryCap; ++i) {
                        const char* rawName = (versionNames[i] != nullptr) ? versionNames[i] : "";
                        uint32_t major = 0u;
                        uint32_t minor = 0u;
                        uint32_t patch = 0u;
                        ParseVersionTuple(rawName, versionIds[i], major, minor, patch);
                        log::Info("FsrDx12Bridge: enumerated provider[%llu]: id=0x%llX name='%s' (major=%u, minor=%u, patch=%u).",
                                  static_cast<unsigned long long>(i),
                                  static_cast<unsigned long long>(versionIds[i]),
                                  rawName,
                                  major,
                                  minor,
                                  patch);

                        if (major == 3u &&
                            IsNewerVersionTuple(minor, patch, versionIds[i],
                                                report.fsr3.supported, bestFsr3Minor, bestFsr3Patch, report.fsr3.versionId)) {
                            report.fsr3.supported = true;
                            report.fsr3.versionId = versionIds[i];
                            bestFsr3Minor         = minor;
                            bestFsr3Patch         = patch;
                            FormatFsrVersionLabel(rawName, "FSR 3.1", report.fsr3.displayName);
                        } else if (major == 4u &&
                                   IsNewerVersionTuple(minor, patch, versionIds[i],
                                                       report.fsr4.supported, bestFsr4Minor, bestFsr4Patch, report.fsr4.versionId)) {
                            report.fsr4.supported = true;
                            report.fsr4.versionId = versionIds[i];
                            bestFsr4Minor         = minor;
                            bestFsr4Patch         = patch;
                            FormatFsrVersionLabel(rawName, "FSR 4", report.fsr4.displayName);
                        }
                    }

                    if (report.fsr3.supported) {
                        PublishDisplayNameLocked(g_fsr3LabelSlots, g_fsr3LabelIdx, g_fsr3DisplayName,
                                                 report.fsr3.displayName);
                    }
                    if (report.fsr4.supported) {
                        PublishDisplayNameLocked(g_fsr4LabelSlots, g_fsr4LabelIdx, g_fsr4DisplayName,
                                                 report.fsr4.displayName);
                    }

                    if (report.fsr3.supported || report.fsr4.supported) {
                        SetCapReason(report, "fsr3=%s fsr4=%s on %ls",
                                     report.fsr3.supported ? report.fsr3.displayName : "none",
                                     report.fsr4.supported ? report.fsr4.displayName : "none",
                                     adapterDesc.Description);
                    } else {
                        SetCapReason(report, "no FSR 3.x or 4.x provider matched (%llu enumerated)",
                                     static_cast<unsigned long long>(queryCap));
                    }
                }
            }

            if (ownsProbeDev && probeD3d12Dev != nullptr) {
                SafeRelease(b.cachedProbeD3d12Dev);
                b.cachedProbeD3d12Dev = probeD3d12Dev;
                b.cachedProbeD3d11Dev = dx11Device;
            }
        }
    }

    SafeRelease(matchedAdapter);
    SafeRelease(dxgiAdapter);

    *g_cachedCap = report;
    PublishFsrSupportStateLocked();
    g_probedDevice.store(dx11Device, std::memory_order_release);
    g_capProbed.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_bridge->lock);

    log::Info("FsrDx12Bridge: probe complete (%s).", report.reason);
    return *g_cachedCap;
}

DWORD WINAPI FsrProbeWorkerProc(LPVOID param) noexcept {
    auto* dev = static_cast<ID3D11Device*>(param);
    g_asyncProbeThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    if (dev != nullptr) {
        if (!g_bridgeShuttingDown.load(std::memory_order_acquire)) {
            (void)ProbeFsrDx12SupportImpl(dev);
            g_probeCompletionDirty.store(true, std::memory_order_release);
        }
        dev->Release();
    }
    AcquireSRWLockShared(&g_asyncProbeLock);
    HANDLE ev = g_asyncProbeDoneEvent;
    g_asyncProbeThreadId.store(0u, std::memory_order_release);
    g_asyncProbeInFlight.store(false, std::memory_order_release);
    if (ev != nullptr) {
        SetEvent(ev);
    }
    ReleaseSRWLockShared(&g_asyncProbeLock);
    return 0u;
}

const FsrDx12CapabilityReport& ProbeFsrDx12Support(ID3D11Device* dx11Device) noexcept {
    WaitForPendingAsyncProbe(5000u);
    return ProbeFsrDx12SupportImpl(dx11Device);
}

void StartAsyncProbeFsrDx12Support(ID3D11Device* dx11Device) noexcept {
    if (dx11Device == nullptr || g_bridgeShuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    if (g_capProbed.load(std::memory_order_acquire) &&
        g_probedDevice.load(std::memory_order_acquire) == dx11Device) {
        return;
    }

    AcquireSRWLockExclusive(&g_asyncProbeLock);
    if (g_bridgeShuttingDown.load(std::memory_order_relaxed) ||
        (g_capProbed.load(std::memory_order_relaxed) &&
         g_probedDevice.load(std::memory_order_relaxed) == dx11Device) ||
        g_asyncProbeInFlight.load(std::memory_order_relaxed)) {
        ReleaseSRWLockExclusive(&g_asyncProbeLock);
        return;
    }

    if (g_asyncProbeThread != nullptr) {
        if (WaitForSingleObject(g_asyncProbeThread, 0u) == WAIT_OBJECT_0) {
            CloseHandle(g_asyncProbeThread);
            g_asyncProbeThread = nullptr;
        } else {
            ReleaseSRWLockExclusive(&g_asyncProbeLock);
            return;
        }
    }

    if (g_asyncProbeDoneEvent == nullptr) {
        g_asyncProbeDoneEvent = CreateEventW(nullptr, TRUE, TRUE, nullptr);
    }
    if (g_asyncProbeDoneEvent != nullptr) {
        ResetEvent(g_asyncProbeDoneEvent);
    }

    dx11Device->AddRef();
    g_asyncProbeInFlight.store(true, std::memory_order_release);
    HANDLE hThread = CreateThread(nullptr, 0, &FsrProbeWorkerProc, dx11Device, 0, nullptr);
    if (hThread != nullptr) {
        g_asyncProbeThread = hThread;
        ReleaseSRWLockExclusive(&g_asyncProbeLock);
        return;
    }

    g_asyncProbeInFlight.store(false, std::memory_order_release);
    if (g_asyncProbeDoneEvent != nullptr) {
        SetEvent(g_asyncProbeDoneEvent);
    }
    ReleaseSRWLockExclusive(&g_asyncProbeLock);

    (void)ProbeFsrDx12SupportImpl(dx11Device);
    g_probeCompletionDirty.store(true, std::memory_order_release);
    dx11Device->Release();
}

bool ConsumeFsrProbeCompletionDirty() noexcept {
    return g_probeCompletionDirty.exchange(false, std::memory_order_acq_rel);
}

const FsrDx12CapabilityReport& GetCachedFsrDx12Capability() noexcept {
    return *g_cachedCap;
}

bool IsFsrFamilySupported(AntiAliasingMode mode) noexcept {
    if (g_bridgeFailed.load(std::memory_order_acquire)) {
        return false;
    }
    if (mode == AntiAliasingMode::Fsr3) {
        return g_cachedCap->fsr3.supported && !g_fsr3Failed.load(std::memory_order_acquire);
    }
    if (mode == AntiAliasingMode::Fsr4) {
        return g_cachedCap->fsr4.supported && !g_fsr4Failed.load(std::memory_order_acquire);
    }
    return false;
}

const char* GetFsrDisplayName(AntiAliasingMode mode) noexcept {
    if (mode == AntiAliasingMode::Fsr3) {
        const char* name = g_fsr3DisplayName.load(std::memory_order_acquire);
        return (name != nullptr && name[0] != '\0') ? name : "FSR 3.1";
    }
    if (mode == AntiAliasingMode::Fsr4) {
        const char* name = g_fsr4DisplayName.load(std::memory_order_acquire);
        return (name != nullptr && name[0] != '\0') ? name : "FSR 4";
    }
    return "";
}

bool QueryFsrJitterPhaseCount(
    AntiAliasingMode mode,
    uint32_t renderWidth,
    uint32_t displayWidth,
    uint32_t& outPhaseCount) noexcept {
    outPhaseCount = 0u;
    if (!IsFidelityFxTemporalUpscaler(mode) || renderWidth == 0u || displayWidth == 0u) {
        return false;
    }
    WaitForPendingAsyncProbe(5000u);

    const uint32_t queryRenderW = (std::min)(renderWidth, displayWidth);
    uint32_t rc = 1u;
    int32_t phaseCount = 0;

    AcquireSRWLockExclusive(&g_bridge->lock);
    FsrBridgeState& b = *g_bridge;
    const uint64_t versionId = GetVersionIdForModeLocked(mode);
    if (b.bridgeDead || versionId == 0ULL || b.pfnQuery == nullptr) {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return false;
    }

    FfxQueryDescUpscaleGetJitterPhaseCount jitterQuery{};
    jitterQuery.header.type   = kFfxApiQueryDescTypeGetJitterPhaseCount;
    jitterQuery.header.pNext  = nullptr;
    jitterQuery.renderWidth   = queryRenderW;
    jitterQuery.displayWidth  = displayWidth;
    jitterQuery.outPhaseCount = &phaseCount;

    if (b.ffxContext != nullptr && b.activeVersionId == versionId) {
        ScopedAmdxcBypassArm bypassArm{};
        rc = b.pfnQuery(&b.ffxContext, &jitterQuery.header);
    } else {
        FfxOverrideVersion overrideVer{};
        overrideVer.header.type  = kFfxApiDescTypeOverrideVersion;
        overrideVer.header.pNext = nullptr;
        overrideVer.versionId    = versionId;
        jitterQuery.header.pNext = &overrideVer.header;
        ScopedAmdxcBypassArm bypassArm{};
        rc = b.pfnQuery(nullptr, &jitterQuery.header);
    }
    ReleaseSRWLockExclusive(&g_bridge->lock);

    if (rc == 0u && phaseCount > 0) {
        outPhaseCount = static_cast<uint32_t>(phaseCount);
        return true;
    }
    return false;
}

bool TryDispatchFsrDx12(
    AntiAliasingMode mode,
    const UpscalerFinalPostInput& input,
    UpscalerFinalPostOutput& output,
    bool enableSharpening,
    float sharpness,
    float cameraFovAngleVertical) noexcept {
    output = UpscalerFinalPostOutput{};

    const bool hasDepth = (input.rawDepthSrv != nullptr || input.linearDepthSrv != nullptr);
    if (!IsFidelityFxTemporalUpscaler(mode) ||
        input.d3dDev == nullptr || input.d3dCtx == nullptr ||
        input.srcHdrSrv == nullptr || input.mvSrv == nullptr || !hasDepth ||
        input.internalWidth < 320u || input.internalHeight < 180u ||
        input.internalWidth > input.displayWidth || input.internalHeight > input.displayHeight) {
        return false;
    }

    WaitForPendingAsyncProbe(5000u);

    if (!IsFsrFamilySupported(mode)) {
        return false;
    }

    const bool wantDebugView  = g_fsrDebugViewActive.load(std::memory_order_acquire);
    const bool wantDebugViz   = (mode == AntiAliasingMode::Fsr4) && wantDebugView;
    const bool wantDebugCheck = (Config::Get().logLevel == LogLevel::Debug) || wantDebugView;

    ID3D11DeviceContext4* ctx4 = nullptr;
    if (FAILED(input.d3dCtx->QueryInterface(__uuidof(ID3D11DeviceContext4), reinterpret_cast<void**>(&ctx4))) ||
        ctx4 == nullptr) {
        AcquireSRWLockExclusive(&g_bridge->lock);
        LatchBridgeFailureLocked(*g_bridge, "ID3D11DeviceContext4 unavailable");
        ReleaseSRWLockExclusive(&g_bridge->lock);
        return false;
    }

    AcquireSRWLockExclusive(&g_bridge->lock);
    FsrBridgeState& b = *g_bridge;

    auto exitLocked = [&]() noexcept -> bool {
        ReleaseSRWLockExclusive(&g_bridge->lock);
        ctx4->Release();
        return false;
    };
    auto failBridgeLocked = [&](const char* reason, HRESULT hr = S_OK) noexcept -> bool {
        LatchBridgeFailureLocked(b, reason, hr);
        return exitLocked();
    };
    auto failFamilyLocked = [&](const char* reason, HRESULT hr = S_OK) noexcept -> bool {
        LatchFamilyFailureLocked(b, mode, reason, hr);
        return exitLocked();
    };

    const uint64_t targetVersionId = GetVersionIdForModeLocked(mode);
    if (b.bridgeDead || targetVersionId == 0ULL) {
        return exitLocked();
    }

    if (b.d3d11Dev != nullptr && b.d3d11Dev != input.d3dDev) {
        ReleaseAllDeviceObjectsLocked(b);
    }

    if (b.d3d12Dev == nullptr) {
        if (!InitializeBridgeDeviceLocked(b, input.d3dDev)) {
            return exitLocked();
        }
    }

    bool switchedContext = false;
    if (!EnsureContextAndResourcesLocked(
            b, mode, targetVersionId,
            input.internalWidth, input.internalHeight,
            input.displayWidth, input.displayHeight,
            wantDebugViz, wantDebugCheck,
            switchedContext)) {
        return exitLocked();
    }

    // 1..3. Prep D3D11 -> DX12 queue wait -> record DX12 barriers + FfxDispatchDescUpscale.
    // Retries once with RGBA16F if the first dispatch on an R11G11B10_FLOAT context fails.
    ID3D11ShaderResourceView* depthSrv = (input.rawDepthSrv != nullptr) ? input.rawDepthSrv : input.linearDepthSrv;
    const bool depthIsRawNdc = (input.rawDepthSrv != nullptr);
    const float dtMs = MeasureQpcDeltaMs(b.qpcFreq, b.lastQpc, b.hasLastQpc);
    const float clampedSharpness = std::isfinite(sharpness)
        ? std::clamp(sharpness, 0.0f, 1.0f)
        : 0.0f;
    constexpr float kDefaultFovY = 1.04719755f;
    constexpr float kPi          = 3.14159265f;
    const float fovY = (std::isfinite(cameraFovAngleVertical) &&
                        cameraFovAngleVertical > 1e-4f &&
                        cameraFovAngleVertical <= kPi)
        ? cameraFovAngleVertical
        : kDefaultFovY;

    bool dispatchEnableSharpening = enableSharpening && (clampedSharpness > 0.0f);
    const bool fuseStage24 =
        (input.stage24PreTmSrv != nullptr) &&
        (input.stage24ExpectedHdrSrv == input.srcHdrSrv);
    ID3D12Resource* activeMvD3d12    = nullptr;
    ID3D12Resource* activeReactD3d12 = nullptr;
    uint32_t slot = 0u;
    for (int attempt = 0; attempt < 2; ++attempt) {
        ID3D12Resource* extMvD3d12 = TryOpenExternalSharedD3d12Locked(
            b, input.mvSrv, input.internalWidth, input.internalHeight, DXGI_FORMAT_R16G16_FLOAT);
        const bool sharedMv = (extMvD3d12 != nullptr);

        ID3D12Resource* extReactD3d12 = (!fuseStage24 && input.reactiveSrv != nullptr)
            ? TryOpenExternalSharedD3d12Locked(
                b, input.reactiveSrv, input.internalWidth, input.internalHeight, DXGI_FORMAT_R8_UNORM)
            : nullptr;
        const bool sharedReact = (extReactD3d12 != nullptr);

        const UINT inBind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (!sharedMv && b.inMv.d3d12Res == nullptr) {
            if (!CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, input.internalWidth, input.internalHeight,
                                     DXGI_FORMAT_R16G16_FLOAT, inBind, true, false, b.inMv)) {
                return failBridgeLocked("shared MV fallback texture allocation failed");
            }
        }
        if (!sharedReact && b.inReactive.d3d12Res == nullptr) {
            if (!CreateSharedTexPair(b.d3d11Dev, b.d3d12Dev, input.internalWidth, input.internalHeight,
                                     DXGI_FORMAT_R8_UNORM, inBind, true, false, b.inReactive)) {
                return failBridgeLocked("shared reactive fallback texture allocation failed");
            }
        }

        activeMvD3d12    = sharedMv ? extMvD3d12 : b.inMv.d3d12Res;
        activeReactD3d12 = sharedReact ? extReactD3d12 : b.inReactive.d3d12Res;

        if (sharedMv && !b.loggedZeroCopyMv) {
            b.loggedZeroCopyMv = true;
            log::Info("FsrDx12Bridge: zero-copy shared MV active (%ux%u R16G16_FLOAT).",
                      input.internalWidth, input.internalHeight);
        }
        if (sharedReact && !b.loggedZeroCopyReact) {
            b.loggedZeroCopyReact = true;
            log::Info("FsrDx12Bridge: zero-copy shared reactive mask active (%ux%u R8_UNORM).",
                      input.internalWidth, input.internalHeight);
        }
        if (fuseStage24 && !b.loggedFusedStage24) {
            b.loggedFusedStage24 = true;
            log::Info("FsrDx12Bridge: fused Stage 24 reactive accum into CS_FsrPrep (halfRes=%d).",
                      input.stage24HalfRes ? 1 : 0);
        }

        if (!EnsureFsrPrepObjects(b.d3d11Dev, "FsrDx12Bridge", b.prep,
                                  b.useR11G11B10, sharedMv, sharedReact, depthIsRawNdc, fuseStage24)) {
            if (b.useR11G11B10 && attempt == 0) {
                b.useR11G11B10 = false;
                if (!EnsureContextAndResourcesLocked(
                        b, mode, targetVersionId,
                        input.internalWidth, input.internalHeight,
                        input.displayWidth, input.displayHeight,
                        wantDebugViz, wantDebugCheck,
                        switchedContext)) {
                    return exitLocked();
                }
                continue;
            }
            return failBridgeLocked("D3D11 prep shader compilation failed");
        }

        ID3D11UnorderedAccessView* const prepUavs[4] = {
            b.inColor.d3d11Uav,
            b.inDepth.d3d11Uav,
            sharedMv ? nullptr : b.inMv.d3d11Uav,
            sharedReact ? nullptr : b.inReactive.d3d11Uav,
        };
        DispatchFsrPrepPass(
            input.d3dCtx, b.prep,
            input.srcHdrSrv, depthSrv, depthIsRawNdc, input.mvSrv, input.reactiveSrv,
            fuseStage24 ? input.stage24PreTmSrv : nullptr, input.stage24HalfRes,
            input.internalWidth, input.internalHeight, input.nearPlane, input.farPlane,
            prepUavs, b.useR11G11B10, sharedMv, sharedReact);

        const uint64_t signalD3d11 = ++b.fenceValue;
        HRESULT hr = ctx4->Signal(b.d3d11Fence, signalD3d11);
        if (FAILED(hr)) {
            return failBridgeLocked("D3D11 fence Signal failed", hr);
        }
        // Submit the D3D11 prep + Signal before D3D12 waits on it so Signal and the post-FSR
        // D3D11 Wait are never batched in the same unflushed D3D11 command buffer.
        input.d3dCtx->Flush();

        slot = b.allocIndex % kAllocatorSlots;
        if (!WaitForD3d12FenceCpu(b, b.allocFenceValues[slot])) {
            const HRESULT hrDev = (b.d3d12Dev != nullptr) ? b.d3d12Dev->GetDeviceRemovedReason() : S_OK;
            return failBridgeLocked("D3D12 command allocator fence wait failed or timed out", hrDev);
        }

        hr = b.d3d12Queue->Wait(b.d3d12Fence, signalD3d11);
        if (FAILED(hr)) {
            return failBridgeLocked("D3D12 queue Wait failed", hr);
        }

        ID3D12CommandAllocator* curAlloc = b.d3d12Allocs[slot];

        hr = curAlloc->Reset();
        if (SUCCEEDED(hr)) {
            hr = b.d3d12CmdList->Reset(curAlloc, nullptr);
        }
        if (FAILED(hr)) {
            return failBridgeLocked("D3D12 command list Reset failed", hr);
        }

        TransitionSharedInputs(b, activeMvD3d12, activeReactD3d12, true);

        const uint32_t colorFfxFmt = b.useR11G11B10
            ? kFfxSurfaceFormatR11G11B10Float
            : kFfxSurfaceFormatR16G16B16A16Float;

        FfxDispatchDescUpscale dd{};
        dd.header.type  = kFfxApiDispatchDescTypeUpscale;
        dd.header.pNext = nullptr;
        dd.commandList  = b.d3d12CmdList;
        dd.color = MakeFfxResource(
            b.inColor.d3d12Res, colorFfxFmt,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.depth = MakeFfxResource(
            b.inDepth.d3d12Res, kFfxSurfaceFormatR32Float,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.motionVectors = MakeFfxResource(
            activeMvD3d12, kFfxSurfaceFormatR16G16Float,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.reactive = MakeFfxResource(
            activeReactD3d12, kFfxSurfaceFormatR8Unorm,
            input.internalWidth, input.internalHeight, kFfxResourceStateComputeRead);
        dd.output = MakeFfxResource(
            b.outColor.d3d12Res, colorFfxFmt,
            input.displayWidth, input.displayHeight, kFfxResourceStateUnorderedAccess);

        dispatchEnableSharpening   = enableSharpening && (clampedSharpness > 0.0f);
        dd.jitterOffset.x          = -input.jitterPxX;
        dd.jitterOffset.y          = +input.jitterPxY;
        dd.motionVectorScale.x     = static_cast<float>(input.internalWidth);
        dd.motionVectorScale.y     = static_cast<float>(input.internalHeight);
        dd.renderSize.width        = input.internalWidth;
        dd.renderSize.height       = input.internalHeight;
        dd.upscaleSize.width       = input.displayWidth;
        dd.upscaleSize.height      = input.displayHeight;
        dd.enableSharpening        = dispatchEnableSharpening;
        dd.sharpness               = clampedSharpness;
        dd.frameTimeDelta          = dtMs;
        dd.preExposure             = 1.0f;
        dd.reset                   = input.historyReset || switchedContext;
        dd.cameraNear              = input.nearPlane;
        dd.cameraFar               = input.farPlane;
        dd.cameraFovAngleVertical  = fovY;
        dd.viewSpaceToMetersFactor = 1.0f;
        dd.flags                   = wantDebugView ? kFfxUpscaleFlagDrawDebugView : 0u;

        const uint32_t rcDispatch = b.pfnDispatch(&b.ffxContext, &dd.header);
        if (rcDispatch != 0u) {
            (void)b.d3d12CmdList->Close();
            if (b.useR11G11B10 && !b.r11TestedForCtx && attempt == 0) {
                log::Warn("FsrDx12Bridge: ffxDispatch failed with R11G11B10_FLOAT (rc=%u); retrying with RGBA16F.", rcDispatch);
                b.useR11G11B10 = false;
                if (!EnsureContextAndResourcesLocked(
                        b, mode, targetVersionId,
                        input.internalWidth, input.internalHeight,
                        input.displayWidth, input.displayHeight,
                        wantDebugViz, wantDebugCheck,
                        switchedContext)) {
                    return exitLocked();
                }
                continue;
            }
            return failFamilyLocked("ffxDispatch failed", static_cast<HRESULT>(rcDispatch));
        }

        b.r11TestedForCtx = true;
        break;
    }

    TransitionSharedInputs(b, activeMvD3d12, activeReactD3d12, false);

    HRESULT hr = b.d3d12CmdList->Close();
    if (FAILED(hr)) {
        return failBridgeLocked("D3D12 command list Close failed", hr);
    }

    ID3D12CommandList* cmdLists[1] = { b.d3d12CmdList };
    b.d3d12Queue->ExecuteCommandLists(1u, cmdLists);

    const uint64_t signalD3d12 = ++b.fenceValue;
    hr = b.d3d12Queue->Signal(b.d3d12Fence, signalD3d12);
    if (FAILED(hr)) {
        return failBridgeLocked("D3D12 queue Signal failed", hr);
    }
    b.allocFenceValues[slot] = signalD3d12;
    b.allocIndex = (slot + 1u) % kAllocatorSlots;
    hr = ctx4->Wait(b.d3d11Fence, signalD3d12);
    if (FAILED(hr)) {
        return failBridgeLocked("D3D11 context Wait failed", hr);
    }

    const HRESULT hrDev = b.d3d12Dev->GetDeviceRemovedReason();
    if (FAILED(hrDev)) {
        return failBridgeLocked("D3D12 device removed", hrDev);
    }

    b.outColor.d3d11Srv->AddRef();
    output.upscaledHdrSrv           = b.outColor.d3d11Srv;
    output.builtInSharpeningApplied = dispatchEnableSharpening;
    ReleaseSRWLockExclusive(&g_bridge->lock);
    ctx4->Release();
    return true;
}

void SetFsrDebugViewActive(bool active) noexcept {
    const bool prev = g_fsrDebugViewActive.exchange(active, std::memory_order_acq_rel);
    if (prev != active) {
        ru::state::NotifyPausedSceneDirty();
    }
}

bool IsFsrDebugViewActive() noexcept {
    return g_fsrDebugViewActive.load(std::memory_order_acquire);
}

void ShutdownFsrDx12Bridge() noexcept {
    g_bridgeShuttingDown.store(true, std::memory_order_release);
    g_fsrDebugViewActive.store(false, std::memory_order_release);

    HANDLE hThread = nullptr;
    AcquireSRWLockExclusive(&g_asyncProbeLock);
    hThread = g_asyncProbeThread;
    g_asyncProbeThread = nullptr;
    ReleaseSRWLockExclusive(&g_asyncProbeLock);

    bool threadExited = true;
    if (hThread != nullptr) {
        threadExited = (WaitForSingleObject(hThread, 5000u) == WAIT_OBJECT_0);
        CloseHandle(hThread);
    } else {
        WaitForPendingAsyncProbe(5000u);
    }

    if (threadExited) {
        HANDLE hEvent = nullptr;
        AcquireSRWLockExclusive(&g_asyncProbeLock);
        hEvent = g_asyncProbeDoneEvent;
        g_asyncProbeDoneEvent = nullptr;
        ReleaseSRWLockExclusive(&g_asyncProbeLock);
        if (hEvent != nullptr) {
            CloseHandle(hEvent);
        }
        g_asyncProbeInFlight.store(false, std::memory_order_release);
        g_asyncProbeThreadId.store(0u, std::memory_order_release);
    }
    g_probeCompletionDirty.store(false, std::memory_order_release);

    AcquireSRWLockExclusive(&g_bridge->lock);
    ReleaseAllDeviceObjectsLocked(*g_bridge);
    g_bridge->pfnCreateContext  = nullptr;
    g_bridge->pfnDestroyContext = nullptr;
    g_bridge->pfnConfigure      = nullptr;
    g_bridge->pfnQuery          = nullptr;
    g_bridge->pfnDispatch       = nullptr;
    g_bridge->bridgeDead        = false;
    g_bridge->loggedDeviceFail  = false;
    g_bridgeFailed.store(false, std::memory_order_release);
    g_fsr3Failed.store(false, std::memory_order_release);
    g_fsr4Failed.store(false, std::memory_order_release);
    PublishFsrSupportStateLocked();
    ResetAmdxcVerifyBypassLocked();
    ReleaseSRWLockExclusive(&g_bridge->lock);
}

} // namespace ru::display
