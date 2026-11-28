// SPDX-License-Identifier: MIT
#include "core/EngineSettings.h"
#include "core/Config.h"
#include "core/Logger.h"
#include "core/Memory.h"
#include "frostbite/Types.h"

#include <windows.h>
#include <MinHook.h>
#pragma warning(push, 0)
#include <safetyhook.hpp>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace ru::engine {
namespace {

// Verified IAT slots in NFS14.exe v1.4.0.0 x64 (.rdata):
// - MSVCR110.dll: __getmainargs (0x1413AA670), __set_app_type (0x1413AA678), _initterm_e (0x1413AA6A8)
// - KERNEL32.dll: GetCommandLineA (0x1413AA1F8)
// __tmainCRTStartup invokes these on the main thread immediately after Core/Activation64.dll
// finishes unpacking and exits the Windows Loader Lock, strictly before WinMain / ExecutionContext.
constexpr uintptr_t kIatMsvcrGetMainArgs  = 0x1413AA670ULL;
constexpr uintptr_t kIatMsvcrSetAppType   = 0x1413AA678ULL;
constexpr uintptr_t kIatMsvcrInitTermE    = 0x1413AA6A8ULL;
constexpr uintptr_t kIatKernelGetCmdLineA = 0x1413AA1F8ULL;
constexpr uintptr_t kExecutionContextMidAddr = 0x14016860DULL;

// Frostbite 3 SettingsManager singleton & lookup routine in NFS14.exe v1.4.0.0 x64:
constexpr uintptr_t kSettingsManagerSingleton   = 0x141CACD28ULL;
constexpr uintptr_t kCachedClientSettingsGlobal = 0x141A4A8D0ULL;
constexpr uintptr_t kClientSettingsClassInfo    = 0x141F717F0ULL;
constexpr uintptr_t kAddrSettingsGetContainer   = 0x14016FAC0ULL;

// NFS14.exe section bounds for safe TypeInfo / ClassInfo reflection:
constexpr uintptr_t kCodeStart     = 0x140001000ULL;
constexpr uintptr_t kCodeEnd       = 0x1413A961CULL;
constexpr uintptr_t kRdataStart    = 0x1413AA000ULL;
constexpr uintptr_t kRdataEnd      = 0x1419F0288ULL;
constexpr uintptr_t kDataStart     = 0x1419F1000ULL;
constexpr uintptr_t kDataEnd       = 0x141DF9CA0ULL;
constexpr uintptr_t kTypeInfoStart = 0x141F27000ULL;
constexpr uintptr_t kTypeInfoEnd   = 0x1420279F8ULL;
constexpr uintptr_t kFieldInfStart = 0x142028000ULL;
constexpr uintptr_t kFieldInfEnd   = 0x142092228ULL;

using FnSetAppType      = void(__cdecl*)(int);
using FnGetMainArgs     = int(__cdecl*)(int*, char***, char***, int, void*);
using FnInitTermE       = int(__cdecl*)(void*, void*);
using FnGetCommandLineA = LPSTR(WINAPI*)();
using FnGetContainer    = void*(__fastcall*)(uintptr_t settingsMgr, const fb::TypeInfo* typeInfo);

SRWLOCK g_iatHookLock = SRWLOCK_INIT;
FnSetAppType g_origSetAppType           = nullptr;
FnGetMainArgs g_origGetMainArgs         = nullptr;
FnInitTermE g_origInitTermE             = nullptr;
FnGetCommandLineA g_origGetCommandLineA = nullptr;
bool g_hookedSetAppType      = false;
bool g_hookedGetMainArgs     = false;
bool g_hookedInitTermE       = false;
bool g_hookedGetCommandLineA = false;
std::atomic<int> g_armedIatHookCount{0};

void (*g_onEngineReadyCallback)() = nullptr;
std::once_flag g_engineReadyOnce;
std::atomic<bool> g_engineReadyFired{false};

SafetyHookMid g_executionContextHook{};
std::vector<std::string> g_persistedArgStrings;
std::vector<char*> g_persistedArgv;

std::atomic<float> g_smoothedFrameDelta{1.0f / 60.0f};

// SettingsManager reflection & synchronization state:
struct SettingsReflectionCache {
    const fb::ClassInfo* ciGameTimeSettings   = nullptr;
    size_t offMaxVariableFps                  = 0;
    size_t offMaxSimFps                       = 0;
    size_t offForceSimRate                    = 0;

    const fb::ClassInfo* ciClientSettings     = nullptr;
    size_t offVisualFrameInterp               = 0xCA;
    size_t offClientVsyncEnable               = 0;

    const fb::ClassInfo* ciAntSettings        = nullptr;
    size_t offInterpolatePoses                = 0;
    size_t offForcePoseUpdate                 = 0;

    const fb::ClassInfo* ciDxDisplaySettings  = nullptr;
    size_t offDxVsyncEnable                   = 0;

    const fb::ClassInfo* ciGameRenderSettings = nullptr;
    size_t offForceVsyncEnable                = 0;
};

SettingsReflectionCache g_settingsMeta{};
FnGetContainer g_origGetContainer = nullptr;
SRWLOCK g_settingsSyncLock = SRWLOCK_INIT;
std::atomic<bool> g_settingsSyncInstalled{false};
std::atomic<uintptr_t> g_observedSettingsMgr{0};
std::atomic<int64_t> g_nextRefreshQpc{0};
int64_t g_qpcFreq = 0;
bool g_loggedSimRateBaseline = false;

std::string ToLower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool IsPointerInsideModule(HMODULE mod, const void* ptr) {
    if (!mod || !ptr) {
        return false;
    }
    const auto base = reinterpret_cast<uintptr_t>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const auto addr = reinterpret_cast<uintptr_t>(ptr);
    return addr >= base && addr < (base + static_cast<uintptr_t>(nt->OptionalHeader.SizeOfImage));
}

void RestoreEarlyIatHooks() {
    AcquireSRWLockExclusive(&g_iatHookLock);
    if (g_hookedSetAppType && g_origSetAppType) {
        mem::PatchVtableSlot(kIatMsvcrSetAppType, reinterpret_cast<void*>(g_origSetAppType), nullptr);
        g_hookedSetAppType = false;
    }
    if (g_hookedGetMainArgs && g_origGetMainArgs) {
        mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(g_origGetMainArgs), nullptr);
        g_hookedGetMainArgs = false;
    }
    if (g_hookedInitTermE && g_origInitTermE) {
        mem::PatchVtableSlot(kIatMsvcrInitTermE, reinterpret_cast<void*>(g_origInitTermE), nullptr);
        g_hookedInitTermE = false;
    }
    if (g_hookedGetCommandLineA && g_origGetCommandLineA) {
        mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(g_origGetCommandLineA), nullptr);
        g_hookedGetCommandLineA = false;
    }
    g_armedIatHookCount.store(0, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatHookLock);
}

void OnExecutionContextCtor(SafetyHookContext& ctx) {
    const int argcOld = static_cast<int>(ctx.rdx);
    char** const argvOld = reinterpret_cast<char**>(ctx.r8);

    if (argcOld <= 0 || argcOld > 512 || !argvOld) {
        log::Warn("ExecutionContext hook saw unexpected argc=%d argv=%p; skipping arg injection", argcOld, argvOld);
        return;
    }

    const Config& cfg = Config::Get();
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argcOld) + 16);

    // Preserve argv[0] (executable path)
    args.emplace_back(argvOld[0] ? argvOld[0] : "NFS14.exe");

    for (int i = 1; i < argcOld; ++i) {
        if (!argvOld[i]) {
            continue;
        }
        const std::string_view tok(argvOld[i]);
        const std::string low = ToLower(tok);

        // Strip physics-breaking simulation rate overrides that conflict with 30 Hz simulation.
        if (low == "-gametime.maxsimfps" || low == "-gametime.forcesimrate") {
            log::Warn(
                "Removed conflicting launch argument '%.*s' so Frostbite physics remain locked at 30 Hz.",
                static_cast<int>(tok.size()),
                tok.data());
            if (i + 1 < argcOld && argvOld[i + 1] && argvOld[i + 1][0] != '-') {
                ++i;
            }
            continue;
        }

        // Deduplicate settings managed by RivalsUnleashed.ini so INI settings take clean precedence.
        const bool managedFlag =
            low == "-gametime.maxvariablefps" ||
            low == "-client.visualframeinterpolation" ||
            low == "-disable-client-correction" ||
            (cfg.vsync != -1 && EqualsIgnoreCase(tok, "-RenderDevice.VsyncEnable")) ||
            (cfg.fixDriverAnimation && (low == "-ant.interpolateposes" || low == "-ant.forceposeupdate"));

        if (managedFlag) {
            if (i + 1 < argcOld && argvOld[i + 1] && argvOld[i + 1][0] != '-') {
                ++i;
            }
            continue;
        }

        // Keep all other arguments (e.g. Frosty's `-dataPath ModData/Default`, `-Render.ForceFov`, etc.).
        args.emplace_back(tok);
    }

    const int effectiveMaxFps = (cfg.maxFps == 0) ? 1000 : cfg.maxFps;

    args.emplace_back("-disable-client-correction");
    args.emplace_back("false");

    args.emplace_back("-Client.VisualFrameInterpolation");
    args.emplace_back("1");

    args.emplace_back("-GameTime.MaxVariableFps");
    args.emplace_back(std::to_string(effectiveMaxFps));

    if (cfg.vsync == 0) {
        args.emplace_back("-RenderDevice.VSyncEnable");
        args.emplace_back("0");
    } else if (cfg.vsync == 1) {
        args.emplace_back("-RenderDevice.VSyncEnable");
        args.emplace_back("1");
    }

    if (cfg.fixDriverAnimation) {
        args.emplace_back("-Ant.InterpolatePoses");
        args.emplace_back("0");
        args.emplace_back("-Ant.ForcePoseUpdate");
        args.emplace_back("1");
    }

    g_persistedArgStrings = std::move(args);
    g_persistedArgv.clear();
    g_persistedArgv.reserve(g_persistedArgStrings.size() + 1);

    std::string summary;
    for (size_t i = 0; i < g_persistedArgStrings.size(); ++i) {
        g_persistedArgv.push_back(g_persistedArgStrings[i].data());
        if (i > 0) {
            if (!summary.empty()) {
                summary += ' ';
            }
            summary += g_persistedArgStrings[i];
        }
    }
    g_persistedArgv.push_back(nullptr);

    ctx.rdx = static_cast<uintptr_t>(g_persistedArgStrings.size());
    ctx.r8 = reinterpret_cast<uintptr_t>(g_persistedArgv.data());

    log::Info("Applied ExecutionContext arguments (%zu tokens): %s", g_persistedArgStrings.size(), summary.c_str());
}

void FireEngineReadyInternal(const char* triggerSource) {
    std::call_once(g_engineReadyOnce, [triggerSource]() {
        g_engineReadyFired.store(true, std::memory_order_release);
        RestoreEarlyIatHooks();

        log::Info("Engine unpack barrier passed via %s; installing hooks.", triggerSource ? triggerSource : "unknown");

        if (mem::IsMemoryReadable(kExecutionContextMidAddr, 16)) {
            g_executionContextHook = safetyhook::create_mid(
                reinterpret_cast<void*>(kExecutionContextMidAddr),
                &OnExecutionContextCtor);
            if (g_executionContextHook) {
                log::Info("Installed ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            } else {
                log::Error("Failed to install ExecutionContext hook at 0x%llX", static_cast<unsigned long long>(kExecutionContextMidAddr));
            }
        } else {
            log::Error("ExecutionContext address 0x%llX is not readable", static_cast<unsigned long long>(kExecutionContextMidAddr));
        }

        if (g_onEngineReadyCallback) {
            g_onEngineReadyCallback();
        }
    });
}

void __cdecl Hooked_SetAppType(int appType) {
    const FnSetAppType orig = g_origSetAppType;
    if (orig) {
        orig(appType);
    }
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!__set_app_type");
    }
}

int __cdecl Hooked_GetMainArgs(int* argc, char*** argv, char*** env, int doWildCard, void* startInfo) {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!__getmainargs");
    }
    const FnGetMainArgs orig = g_origGetMainArgs;
    return orig ? orig(argc, argv, env, doWildCard, startInfo) : 0;
}

int __cdecl Hooked_InitTermE(void* pfbegin, void* pfend) {
    const FnInitTermE orig = g_origInitTermE;
    const int rc = orig ? orig(pfbegin, pfend) : 0;
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("MSVCR110!_initterm_e");
    }
    return rc;
}

LPSTR WINAPI Hooked_GetCommandLineA() {
    const FnGetCommandLineA orig = g_origGetCommandLineA;
    LPSTR cmd = orig ? orig() : nullptr;
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("KERNEL32!GetCommandLineA");
    }
    return cmd;
}

int TryArmEarlyIatHooks(bool logDiagnostics) {
    if (g_engineReadyFired.load(std::memory_order_acquire)) {
        return 0;
    }

    AcquireSRWLockExclusive(&g_iatHookLock);
    if (g_engineReadyFired.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&g_iatHookLock);
        return 0;
    }

    int newlyArmed = 0;
    HMODULE hMsvcr = GetModuleHandleW(L"MSVCR110.dll");
    if (hMsvcr) {
        if (!g_hookedSetAppType && mem::IsMemoryReadable(kIatMsvcrSetAppType, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrSetAppType);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrSetAppType, reinterpret_cast<void*>(&Hooked_SetAppType), &orig)) {
                    g_origSetAppType = reinterpret_cast<FnSetAppType>(orig);
                    g_hookedSetAppType = true;
                    ++newlyArmed;
                }
            }
        }

        if (!g_hookedGetMainArgs && mem::IsMemoryReadable(kIatMsvcrGetMainArgs, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrGetMainArgs);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrGetMainArgs, reinterpret_cast<void*>(&Hooked_GetMainArgs), &orig)) {
                    g_origGetMainArgs = reinterpret_cast<FnGetMainArgs>(orig);
                    g_hookedGetMainArgs = true;
                    ++newlyArmed;
                }
            }
        }

        if (!g_hookedInitTermE && mem::IsMemoryReadable(kIatMsvcrInitTermE, sizeof(void*))) {
            void* cur = *reinterpret_cast<void* const*>(kIatMsvcrInitTermE);
            if (IsPointerInsideModule(hMsvcr, cur)) {
                void* orig = nullptr;
                if (mem::PatchVtableSlot(kIatMsvcrInitTermE, reinterpret_cast<void*>(&Hooked_InitTermE), &orig)) {
                    g_origInitTermE = reinterpret_cast<FnInitTermE>(orig);
                    g_hookedInitTermE = true;
                    ++newlyArmed;
                }
            }
        }
    }

    HMODULE hKernel32 = GetModuleHandleW(L"KERNEL32.dll");
    if (hKernel32 && !g_hookedGetCommandLineA && mem::IsMemoryReadable(kIatKernelGetCmdLineA, sizeof(void*))) {
        void* cur = *reinterpret_cast<void* const*>(kIatKernelGetCmdLineA);
        if (IsPointerInsideModule(hKernel32, cur)) {
            void* orig = nullptr;
            if (mem::PatchVtableSlot(kIatKernelGetCmdLineA, reinterpret_cast<void*>(&Hooked_GetCommandLineA), &orig)) {
                g_origGetCommandLineA = reinterpret_cast<FnGetCommandLineA>(orig);
                g_hookedGetCommandLineA = true;
                ++newlyArmed;
            }
        }
    }

    const int totalArmed =
        (g_hookedSetAppType ? 1 : 0) +
        (g_hookedGetMainArgs ? 1 : 0) +
        (g_hookedInitTermE ? 1 : 0) +
        (g_hookedGetCommandLineA ? 1 : 0);
    g_armedIatHookCount.store(totalArmed, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_iatHookLock);

    if (logDiagnostics) {
        uintptr_t rawSetApp = 0;
        uintptr_t rawCmdLine = 0;
        if (mem::IsMemoryReadable(kIatMsvcrSetAppType, sizeof(uintptr_t))) {
            rawSetApp = *reinterpret_cast<const uintptr_t*>(kIatMsvcrSetAppType);
        }
        if (mem::IsMemoryReadable(kIatKernelGetCmdLineA, sizeof(uintptr_t))) {
            rawCmdLine = *reinterpret_cast<const uintptr_t*>(kIatKernelGetCmdLineA);
        }
        log::Info(
            "Bootstrap: armed %d early IAT hook(s) (MSVCR110=%p, slot[__set_app_type]=0x%llX, slot[GetCommandLineA]=0x%llX).",
            totalArmed,
            reinterpret_cast<void*>(hMsvcr),
            static_cast<unsigned long long>(rawSetApp),
            static_cast<unsigned long long>(rawCmdLine));
    } else if (newlyArmed > 0) {
        log::Info("Bootstrap: armed %d deferred IAT hook(s) (total=%d).", newlyArmed, totalArmed);
    }

    return totalArmed;
}

DWORD WINAPI DeferredUnpackWatchdogThread(LPVOID) {
    // Runs only after OS releases the Loader Lock.
    // IMPORTANT: When early IAT hooks ARE armed, give the main thread a 2.5s grace window after
    // unpack detection so __tmainCRTStartup (or DirectInput8Create/D3D11CreateDevice) fires
    // synchronously without background thread suspension racing Activation64.dll's LoadLibrary loop.
    ULONGLONG unpackDetectedTick = 0;

    for (int attempt = 0; attempt < 12000; ++attempt) {
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
            return 0;
        }
        Sleep(5);
        if (g_engineReadyFired.load(std::memory_order_acquire)) {
            return 0;
        }

        if (g_armedIatHookCount.load(std::memory_order_acquire) < 4) {
            TryArmEarlyIatHooks(false);
        }

        if (mem::IsExecutableUnpacked()) {
            const ULONGLONG now = GetTickCount64();
            if (unpackDetectedTick == 0) {
                unpackDetectedTick = now;
            }
            const ULONGLONG elapsedMs = now - unpackDetectedTick;
            const bool hasIatHooks = g_armedIatHookCount.load(std::memory_order_acquire) > 0;
            const ULONGLONG graceMs = hasIatHooks ? 2500ULL : 500ULL;

            if (elapsedMs >= graceMs) {
                FireEngineReadyInternal("DeferredUnpackWatchdog");
                return 0;
            }
        }
    }

    if (!g_engineReadyFired.load(std::memory_order_acquire)) {
        log::Warn("Deferred unpack watchdog timed out waiting for NFS14.exe .text unpack.");
    }
    return 0;
}

// ============================================================================
// Direct In-Memory fb::SettingsManager Reflection & Synchronization
// ============================================================================

bool IsValidTypeInfoAddress(uintptr_t addr, size_t sz = sizeof(fb::ClassInfo)) {
    return (addr >= kTypeInfoStart && addr + sz <= kTypeInfoEnd) ||
           (addr >= kDataStart && addr + sz <= kDataEnd);
}

bool IsValidRdataCString(const char* str) {
    const auto addr = reinterpret_cast<uintptr_t>(str);
    if (addr < kRdataStart || addr + 2 >= kRdataEnd) {
        return false;
    }
    const size_t maxLen = std::min<size_t>(128, kRdataEnd - addr);
    if (str[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < maxLen; ++i) {
        const unsigned char c = static_cast<unsigned char>(str[i]);
        if (c == '\0') {
            return i >= 2;
        }
        if (c < 0x20 || c > 0x7E) {
            return false;
        }
    }
    return false;
}

const char* SafeGetTypeInfoName(const fb::TypeInfo* ti) {
    const auto tiAddr = reinterpret_cast<uintptr_t>(ti);
    if (!IsValidTypeInfoAddress(tiAddr, sizeof(fb::TypeInfo))) {
        return nullptr;
    }
    const fb::TypeInfo::TypeInfoData* data = ti->getTypeInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    if (!IsValidTypeInfoAddress(dataAddr, sizeof(fb::TypeInfo::TypeInfoData)) &&
        !(dataAddr >= kRdataStart && dataAddr + sizeof(fb::TypeInfo::TypeInfoData) <= kRdataEnd)) {
        return nullptr;
    }
    return IsValidRdataCString(data->name) ? data->name : nullptr;
}

const char* SafeGetClassInfoName(const fb::ClassInfo* ci) {
    const auto ciAddr = reinterpret_cast<uintptr_t>(ci);
    if (!IsValidTypeInfoAddress(ciAddr, sizeof(fb::ClassInfo))) {
        return nullptr;
    }
    const fb::ClassInfoData* data = ci->getClassInfoData();
    const auto dataAddr = reinterpret_cast<uintptr_t>(data);
    if (!IsValidTypeInfoAddress(dataAddr, sizeof(fb::ClassInfoData)) &&
        !(dataAddr >= kRdataStart && dataAddr + sizeof(fb::ClassInfoData) <= kRdataEnd)) {
        return nullptr;
    }
    return IsValidRdataCString(data->basicInfo.name) ? data->basicInfo.name : nullptr;
}

size_t FindVerifiedFieldOffset(
    const fb::ClassInfo* ci,
    const char* fieldName,
    const char* expectedTypeName) {
    if (!ci || !SafeGetClassInfoName(ci)) {
        return 0;
    }
    const fb::u16 totalSize = ci->getSize();
    const fb::ClassInfo* cur = ci;

    for (int depth = 0; depth < 16 && cur != nullptr; ++depth) {
        if (!SafeGetClassInfoName(cur)) {
            break;
        }
        const fb::ClassInfoData* data = cur->getClassInfoData();
        const fb::u8 count = data->basicInfo.fieldCount;
        const fb::FieldInfoData* fields = data->fields;
        const auto fieldsAddr = reinterpret_cast<uintptr_t>(fields);

        if (count > 0 && fields != nullptr) {
            const size_t span = static_cast<size_t>(count) * sizeof(fb::FieldInfoData);
            const bool validSpan =
                (fieldsAddr >= kFieldInfStart && fieldsAddr + span <= kFieldInfEnd) ||
                (fieldsAddr >= kTypeInfoStart && fieldsAddr + span <= kTypeInfoEnd) ||
                (fieldsAddr >= kRdataStart && fieldsAddr + span <= kRdataEnd) ||
                mem::IsMemoryReadable(fieldsAddr, span);

            if (validSpan) {
                for (fb::u8 i = 0; i < count; ++i) {
                    const char* fname = fields[i].name;
                    if (!IsValidRdataCString(fname) || std::strcmp(fname, fieldName) != 0) {
                        continue;
                    }
                    const size_t off = static_cast<size_t>(fields[i].fieldOffset);
                    if (off < sizeof(fb::DataContainer) || (totalSize > 0 && off >= totalSize)) {
                        continue;
                    }
                    if (expectedTypeName != nullptr && fields[i].fieldTypePtr != nullptr) {
                        const char* ftype = SafeGetTypeInfoName(fields[i].fieldTypePtr);
                        if (ftype && std::strcmp(ftype, expectedTypeName) != 0) {
                            continue;
                        }
                    }
                    return off;
                }
            }
        }

        const fb::ClassInfo* next = cur->getSuperClass();
        if (next == cur) {
            break;
        }
        cur = next;
    }
    return 0;
}

void InspectCandidateSettingsClass(const fb::ClassInfo* ci) {
    const char* cname = SafeGetClassInfoName(ci);
    if (!cname) {
        return;
    }

    if (!g_settingsMeta.ciGameTimeSettings && std::strcmp(cname, "GameTimeSettings") == 0) {
        g_settingsMeta.ciGameTimeSettings = ci;
        g_settingsMeta.offMaxVariableFps  = FindVerifiedFieldOffset(ci, "MaxVariableFps", "Float32");
        g_settingsMeta.offMaxSimFps       = FindVerifiedFieldOffset(ci, "MaxSimFps", "Float32");
        g_settingsMeta.offForceSimRate    = FindVerifiedFieldOffset(ci, "ForceSimRate", "Float32");
    } else if (!g_settingsMeta.ciClientSettings && std::strcmp(cname, "ClientSettings") == 0) {
        g_settingsMeta.ciClientSettings    = ci;
        const size_t vfiOff                = FindVerifiedFieldOffset(ci, "VisualFrameInterpolation", "Boolean");
        if (vfiOff != 0) {
            g_settingsMeta.offVisualFrameInterp = vfiOff;
        }
        g_settingsMeta.offClientVsyncEnable = FindVerifiedFieldOffset(ci, "VsyncEnable", "Boolean");
    } else if (!g_settingsMeta.ciAntSettings && std::strcmp(cname, "AntSettings") == 0) {
        g_settingsMeta.ciAntSettings     = ci;
        g_settingsMeta.offInterpolatePoses = FindVerifiedFieldOffset(ci, "InterpolatePoses", "Boolean");
        g_settingsMeta.offForcePoseUpdate  = FindVerifiedFieldOffset(ci, "ForcePoseUpdate", "Boolean");
    } else if (!g_settingsMeta.ciDxDisplaySettings && std::strcmp(cname, "DxDisplaySettings") == 0) {
        g_settingsMeta.ciDxDisplaySettings = ci;
        g_settingsMeta.offDxVsyncEnable    = FindVerifiedFieldOffset(ci, "VSyncEnable", "Boolean");
    } else if (!g_settingsMeta.ciGameRenderSettings && std::strcmp(cname, "GameRenderSettings") == 0) {
        g_settingsMeta.ciGameRenderSettings = ci;
        g_settingsMeta.offForceVsyncEnable  = FindVerifiedFieldOffset(ci, "ForceVSyncEnable", "Boolean");
    }
}

void ResolveSettingsReflectionMetadata() {
    // 1. Walk Frostbite's TypeInfo::m_pNext intrusive list starting from verified ClientSettings ClassInfo.
    std::unordered_set<uintptr_t> visited;
    visited.reserve(8192);

    uintptr_t curAddr = kClientSettingsClassInfo;
    for (size_t step = 0; step < 32768 && IsValidTypeInfoAddress(curAddr, sizeof(fb::TypeInfo)); ++step) {
        if (!visited.insert(curAddr).second) {
            break;
        }
        if (IsValidTypeInfoAddress(curAddr, sizeof(fb::ClassInfo))) {
            InspectCandidateSettingsClass(reinterpret_cast<const fb::ClassInfo*>(curAddr));
        }
        const auto* ti = reinterpret_cast<const fb::TypeInfo*>(curAddr);
        curAddr = reinterpret_cast<uintptr_t>(ti->m_pNext);
    }

    // 2. Also scan .rdata ITypedObject::getType() vtable slot[0] leaf stubs (`48 8D 05 disp32 C3`)
    // in case ClientSettings sat mid-chain in m_pNext and some Settings classes preceded it!
    if (mem::IsMemoryReadable(kRdataStart, kRdataEnd - kRdataStart)) {
        for (uintptr_t vt = kRdataStart; vt + sizeof(uintptr_t) <= kRdataEnd; vt += sizeof(uintptr_t)) {
            const uintptr_t fnAddr = *reinterpret_cast<const uintptr_t*>(vt);
            if (fnAddr < kCodeStart || fnAddr + 8 > kCodeEnd) {
                continue;
            }
            const auto* code = reinterpret_cast<const uint8_t*>(fnAddr);
            if (code[0] == 0x48 && code[1] == 0x8D && code[2] == 0x05 && code[7] == 0xC3) {
                const int32_t disp = *reinterpret_cast<const int32_t*>(code + 3);
                const uintptr_t tiAddr = static_cast<uintptr_t>(static_cast<intptr_t>(fnAddr + 7) + disp);
                if (IsValidTypeInfoAddress(tiAddr, sizeof(fb::ClassInfo)) && visited.insert(tiAddr).second) {
                    InspectCandidateSettingsClass(reinterpret_cast<const fb::ClassInfo*>(tiAddr));
                }
            }
        }
    }

    // 3. Fallback direct scan of the 1 MB typeinfo section in case any Settings ClassInfo
    // preceded ClientSettings in m_pNext and used a jump-thunk getType() stub.
    if ((!g_settingsMeta.ciGameTimeSettings || !g_settingsMeta.ciClientSettings ||
         !g_settingsMeta.ciAntSettings || !g_settingsMeta.ciDxDisplaySettings ||
         !g_settingsMeta.ciGameRenderSettings) &&
        mem::IsMemoryReadable(kTypeInfoStart, kTypeInfoEnd - kTypeInfoStart)) {
        for (uintptr_t addr = kTypeInfoStart; addr + sizeof(fb::ClassInfo) <= kTypeInfoEnd; addr += alignof(void*)) {
            if (visited.contains(addr)) {
                continue;
            }
            const auto* candidate = reinterpret_cast<const fb::ClassInfo*>(addr);
            if (SafeGetClassInfoName(candidate) != nullptr) {
                visited.insert(addr);
                InspectCandidateSettingsClass(candidate);
            }
        }
    }

    if (!g_settingsMeta.ciClientSettings && IsValidTypeInfoAddress(kClientSettingsClassInfo)) {
        g_settingsMeta.ciClientSettings = reinterpret_cast<const fb::ClassInfo*>(kClientSettingsClassInfo);
    }

    log::Info(
        "SettingsManager reflection: GameTime=%p(MaxVarFps=+0x%zX), Client=%p(VFI=+0x%zX,Vsync=+0x%zX), "
        "Ant=%p(Interp=+0x%zX,Force=+0x%zX), DxDisplay=%p(VSync=+0x%zX), GameRender=%p(ForceVSync=+0x%zX)",
        reinterpret_cast<const void*>(g_settingsMeta.ciGameTimeSettings),
        g_settingsMeta.offMaxVariableFps,
        reinterpret_cast<const void*>(g_settingsMeta.ciClientSettings),
        g_settingsMeta.offVisualFrameInterp,
        g_settingsMeta.offClientVsyncEnable,
        reinterpret_cast<const void*>(g_settingsMeta.ciAntSettings),
        g_settingsMeta.offInterpolatePoses,
        g_settingsMeta.offForcePoseUpdate,
        reinterpret_cast<const void*>(g_settingsMeta.ciDxDisplaySettings),
        g_settingsMeta.offDxVsyncEnable,
        reinterpret_cast<const void*>(g_settingsMeta.ciGameRenderSettings),
        g_settingsMeta.offForceVsyncEnable);
}

void ApplySettingsToContainer(const fb::TypeInfo* typeInfo, void* rawContainer) {
    if (!typeInfo || !rawContainer) {
        return;
    }

    auto* bytes = static_cast<uint8_t*>(rawContainer);
    const Config& cfg = Config::Get();
    const float desiredMaxFps = static_cast<float>((cfg.maxFps == 0) ? 1000 : cfg.maxFps);

    if (typeInfo == g_settingsMeta.ciGameTimeSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (!g_loggedSimRateBaseline) {
            const float curSim = (g_settingsMeta.offMaxSimFps != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offMaxSimFps)
                                     : -1.0f;
            const float curForce = (g_settingsMeta.offForceSimRate != 0)
                                       ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offForceSimRate)
                                       : -1.0f;
            const float curVar = (g_settingsMeta.offMaxVariableFps != 0)
                                     ? *reinterpret_cast<const float*>(bytes + g_settingsMeta.offMaxVariableFps)
                                     : -1.0f;
            log::Info(
                "SettingsManager: observed GameTimeSettings (MaxVariableFps=%.1f, MaxSimFps=%.1f, ForceSimRate=%.1f)",
                curVar,
                curSim,
                curForce);
            g_loggedSimRateBaseline = true;
        }

        if (g_settingsMeta.offMaxVariableFps != 0) {
            auto* maxVarPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offMaxVariableFps);
            if (std::fabs(*maxVarPtr - desiredMaxFps) > 0.05f) {
                const float prev = *maxVarPtr;
                *maxVarPtr = desiredMaxFps;
                log::Info("SettingsManager: set GameTimeSettings.MaxVariableFps: %.1f -> %.1f", prev, desiredMaxFps);
            }
        }

        // Guard against external user.cfg / launch option >30 Hz physics overrides.
        if (g_settingsMeta.offMaxSimFps != 0) {
            auto* maxSimPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offMaxSimFps);
            if (*maxSimPtr > 30.5f) {
                const float prev = *maxSimPtr;
                *maxSimPtr = 30.0f;
                log::Warn("SettingsManager: clamped GameTimeSettings.MaxSimFps: %.1f -> 30.0", prev);
            }
        }
        if (g_settingsMeta.offForceSimRate != 0) {
            auto* forceSimPtr = reinterpret_cast<float*>(bytes + g_settingsMeta.offForceSimRate);
            if (*forceSimPtr > 30.5f) {
                const float prev = *forceSimPtr;
                *forceSimPtr = 0.0f;
                log::Warn("SettingsManager: reset GameTimeSettings.ForceSimRate: %.1f -> 0.0", prev);
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciClientSettings) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offVisualFrameInterp != 0) {
            auto* vfiPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offVisualFrameInterp);
            if (*vfiPtr != 1) {
                *vfiPtr = 1;
                log::Info("SettingsManager: enabled ClientSettings.VisualFrameInterpolation=1");
            }
        }
        if (cfg.vsync != -1 && g_settingsMeta.offClientVsyncEnable != 0) {
            const uint8_t want = (cfg.vsync == 1) ? 1u : 0u;
            auto* vsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offClientVsyncEnable);
            if (*vsPtr != want) {
                *vsPtr = want;
                log::Info("SettingsManager: set ClientSettings.VsyncEnable=%u", static_cast<unsigned>(want));
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciAntSettings && cfg.fixDriverAnimation) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offInterpolatePoses != 0) {
            auto* ipPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offInterpolatePoses);
            if (*ipPtr != 0) {
                *ipPtr = 0;
                log::Info("SettingsManager: set AntSettings.InterpolatePoses=0");
            }
        }
        if (g_settingsMeta.offForcePoseUpdate != 0) {
            auto* fpPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offForcePoseUpdate);
            if (*fpPtr != 1) {
                *fpPtr = 1;
                log::Info("SettingsManager: set AntSettings.ForcePoseUpdate=1");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciDxDisplaySettings && cfg.vsync != -1) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offDxVsyncEnable != 0) {
            const uint8_t want = (cfg.vsync == 1) ? 1u : 0u;
            auto* vsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offDxVsyncEnable);
            if (*vsPtr != want) {
                *vsPtr = want;
                log::Info("SettingsManager: set DxDisplaySettings.VSyncEnable=%u", static_cast<unsigned>(want));
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
        return;
    }

    if (typeInfo == g_settingsMeta.ciGameRenderSettings && cfg.vsync == 0) {
        AcquireSRWLockExclusive(&g_settingsSyncLock);
        if (g_settingsMeta.offForceVsyncEnable != 0) {
            auto* fvsPtr = reinterpret_cast<uint8_t*>(bytes + g_settingsMeta.offForceVsyncEnable);
            if (*fvsPtr != 0) {
                *fvsPtr = 0;
                log::Info("SettingsManager: cleared GameRenderSettings.ForceVSyncEnable=0");
            }
        }
        ReleaseSRWLockExclusive(&g_settingsSyncLock);
    }
}

void* __fastcall Hooked_SettingsManager_GetContainer(uintptr_t settingsMgr, const fb::TypeInfo* typeInfo) {
    void* container = g_origGetContainer ? g_origGetContainer(settingsMgr, typeInfo) : nullptr;
    if (settingsMgr != 0 && container != nullptr) {
        if (g_observedSettingsMgr.load(std::memory_order_relaxed) == 0) {
            g_observedSettingsMgr.store(settingsMgr, std::memory_order_release);
        }
        ApplySettingsToContainer(typeInfo, container);
    }
    return container;
}

void SyncKnownSettingsContainersNow(bool allowSingletonProbe) {
    if (!g_origGetContainer) {
        return;
    }

    uintptr_t mgr = g_observedSettingsMgr.load(std::memory_order_acquire);
    if (mgr == 0) {
        // Before WinMain constructs SettingsManager, only probe kSettingsManagerSingleton if
        // Frostbite's cached ClientSettings pointer (0x141A4A8D0) is already non-null. Once
        // D3D11 Present is running (allowSingletonProbe == true), SettingsManager is live.
        const bool cachedReady =
            mem::IsMemoryReadable(kCachedClientSettingsGlobal, sizeof(uintptr_t)) &&
            *reinterpret_cast<const uintptr_t*>(kCachedClientSettingsGlobal) != 0;
        const bool singletonReady =
            allowSingletonProbe &&
            mem::IsMemoryReadable(kSettingsManagerSingleton, sizeof(uintptr_t)) &&
            *reinterpret_cast<const uintptr_t*>(kSettingsManagerSingleton) != 0;
        if (cachedReady || singletonReady) {
            mgr = kSettingsManagerSingleton;
            g_observedSettingsMgr.store(mgr, std::memory_order_release);
        }
    }

    if (mgr == 0) {
        return;
    }

    const fb::ClassInfo* const targets[] = {
        g_settingsMeta.ciGameTimeSettings,
        g_settingsMeta.ciClientSettings,
        g_settingsMeta.ciAntSettings,
        g_settingsMeta.ciDxDisplaySettings,
        g_settingsMeta.ciGameRenderSettings,
    };

    for (const fb::ClassInfo* ci : targets) {
        if (!ci) {
            continue;
        }
        void* container = g_origGetContainer(mgr, ci);
        if (container != nullptr) {
            ApplySettingsToContainer(ci, container);
        }
    }
}

} // namespace

void InstallEarlyExecutionContextHook(void (*onEngineReadyCallback)()) {
    g_onEngineReadyCallback = onEngineReadyCallback;

    TryArmEarlyIatHooks(true);

    // Spawn lightweight fallback watchdog for late-injected ASI loaders or deferred IAT binding.
    HANDLE hThread = CreateThread(nullptr, 0, &DeferredUnpackWatchdogThread, nullptr, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    }
}

void TriggerEngineReadyIfUnpacked() {
    if (!g_engineReadyFired.load(std::memory_order_acquire) && mem::IsExecutableUnpacked()) {
        FireEngineReadyInternal("ProxyEntrypoint");
    }
}

void InstallSettingsManagerSync() {
    if (g_settingsSyncInstalled.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    LARGE_INTEGER freq{};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0) {
        g_qpcFreq = freq.QuadPart;
    }

    ResolveSettingsReflectionMetadata();

    auto* target = reinterpret_cast<void*>(kAddrSettingsGetContainer);
    if (MH_CreateHook(
            target,
            reinterpret_cast<void*>(&Hooked_SettingsManager_GetContainer),
            reinterpret_cast<void**>(&g_origGetContainer)) == MH_OK &&
        MH_EnableHook(target) == MH_OK) {
        log::Info("Installed SettingsManager::getContainer hook at 0x%llX", static_cast<unsigned long long>(kAddrSettingsGetContainer));
        SyncKnownSettingsContainersNow(false);
    } else {
        log::Warn("Failed to hook SettingsManager::getContainer at 0x%llX", static_cast<unsigned long long>(kAddrSettingsGetContainer));
    }
}

void RefreshEngineSettings() {
    if (!g_settingsSyncInstalled.load(std::memory_order_acquire) || !g_origGetContainer || g_qpcFreq <= 0) {
        return;
    }

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t nextAllowed = g_nextRefreshQpc.load(std::memory_order_relaxed);
    if (now.QuadPart < nextAllowed) {
        return;
    }

    // Throttle container re-verification to once every 0.5 seconds so Present overhead is zero.
    const int64_t interval = g_qpcFreq / 2;
    if (g_nextRefreshQpc.compare_exchange_strong(
            nextAllowed,
            now.QuadPart + interval,
            std::memory_order_relaxed,
            std::memory_order_relaxed)) {
        SyncKnownSettingsContainersNow(true);
    }
}

void UpdateFrameDelta(float dtSeconds) {
    if (!std::isfinite(dtSeconds) || dtSeconds <= 0.0001f || dtSeconds >= 0.25f) {
        return;
    }

    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    const float clamped = std::clamp(dtSeconds, kMinDt, kMaxDt);

    const float prev = g_smoothedFrameDelta.load(std::memory_order_relaxed);
    const float smoothed = std::clamp(prev + 0.15f * (clamped - prev), kMinDt, kMaxDt);
    g_smoothedFrameDelta.store(smoothed, std::memory_order_relaxed);
}

float GetSmoothedFrameDelta() {
    constexpr float kMinDt = 1.0f / 240.0f;
    constexpr float kMaxDt = 1.0f / 30.0f;
    return std::clamp(g_smoothedFrameDelta.load(std::memory_order_relaxed), kMinDt, kMaxDt);
}

} // namespace ru::engine
