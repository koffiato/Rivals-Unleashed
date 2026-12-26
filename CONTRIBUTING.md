# Contributing to Rivals Unleashed

Contributions are welcome, including bug reports, reverse-engineering findings, engine/rendering fixes, performance improvements, and documentation updates. See [README.md](README.md) for user installation and feature overview, and [CHANGES.md](CHANGES.md) for the technical breakdown of every subsystem.

## Scope and Target Binary

Rivals Unleashed targets the unmodified retail 64-bit Windows PC executable of **Need for Speed: Rivals**:

- **Target binary**: `NFS14.exe` x64 v1.4.0.0 (image base `0x140000000`, PE timestamp `0x52F0EC6F`)
- **Platform**: Windows 10/11 (x64)
- **Shipping outputs**: `dinput8.dll` (minimal DirectInput8 proxy and ASI loader), `Scripts/RivalsUnleashed.asi` (mod plugin), `Scripts/RivalsUnleashed.ini`, `ReadMe.txt`, and `Licenses/`

Helper processes in the game directory (such as `ActivationUI.exe`) must be ignored on attach. At startup, the loader waits for `Core/Activation64.dll` to finish decrypting `NFS14.exe` before installing subsystem hooks rather than modifying or bypassing DRM.

### Non-Goals

Contributions outside the project's technical restoration, performance, and quality-of-life scope are not accepted, including:

- Cheats, trainers, gameplay exploits, or multiplayer advantages
- Progression, currency (Speed Points), vehicle, or DLC unlockers
- DRM bypasses, cracked-executable support, or redistributed game files

## Core Design Principles

1. **Preserve 30 FPS vanilla behavior 1:1.** Simulation stays locked at 30 Hz (`GameTimeSettings.MaxSimFps = 30`). Any framerate unlock, interpolation, slow-motion, audio, camera, or physics change must reproduce stock 30 FPS behavior at 30 FPS (`TimeScale == 1.0`).
2. **Stay runtime-only and Frosty-free.** Apply all hooks, blueprint rewires, and shader replacements in memory at runtime without modifying shipped game files. Preserve compatibility with Frosty Mod Manager (including custom `-dataPath` arguments and unrelated command-line flags).
3. **Keep save files vanilla-compatible.** Extended options and quality tiers that do not exist in stock `NFS14.exe` (such as `HbaoFull`, `GTAO`, `Unleashed` lighting/reflections, and custom tonemappers) must be persisted in `RivalsUnleashed.ini` rather than Frostbite's profile save data so removing the mod leaves saves compatible with stock `NFS14.exe`.
4. **Keep AllDrive and multiplayer fair.** Do not alter simulation tick rate, physics authority, or gameplay balance. Features that pause simulation or manipulate world state (such as Single-Player Pause and Photo Mode time/world controls) must stay disabled in online AllDrive sessions.
5. **Do not commit proprietary or game-shipped material.** Never commit extracted game files, Frostbite EBX/CAS assets, copyrighted third-party binaries, or private keys.
6. **Keep the repository self-contained.** Code comments, hook labels, runtime logs, `CHANGES.md`, and commit messages must stand on their own. Do not reference private local paths, external reverse-engineering dumps, or private tracking IDs.

## Repository Layout

```text
config/                  Shipped RivalsUnleashed.ini template (CRLF)
packaging/               ReadMe.txt.in template and license texts copied into staged builds
external/                Vendored third-party libraries (safetyhook + Zydis, tracy)
assets/                  README logo and screenshots
src/
  loader/                AsiLoader.cpp (minimal dinput8.dll), DllMain.cpp, ProfilerBridge.cpp, ProxyDInput8.def, Version.rc, single-instance guard, phased kSubsystems bootstrap
  core/                  Config, HookTransaction, Memory, SehMemory, NoDestruct, SideTable, Logger, Callbacks, RuntimeState, ProfilerBridge.h, HangDebugger, Version.h.in
  frostbite/             DRM unpack bootstrap, Types.h, Singletons.h, EngineSettings, EnginePatches, BlueprintPatcher, EbxBuilder, engine/physics/streaming fixes
  interpolation/         30 Hz -> render FPS interpolation (vehicles, wheels/FX, cameras, drivers/aero, helicopters, weapons, UI/world)
  display/               RHI/DX12 bridge (D3d11Helpers, Dx11RhiOpt, FsrDx12Bridge, UpscalerTypes), window/latency (DisplayHub, AntiLag2, NvidiaReflex, HudScalingFix), and WorldRenderer pass pipeline (RenderPipeline, AA, jitter/MV, AO, shadows, reflections, DoF, auto-exposure, tonemapping)
  audio/                 Engine/spatial audio timing, EAAudioCore fixes, LFE routing, headphone binaural DSP
  gameplay/              Single-player pause, intro skip, video playback, loading/streaming pacing, save hardening, EMP/event fixes, online/Blaze, Discord RPC
  input/                 Raw input, Alt-Tab input recovery, stick deadzone, Xbox Impulse Triggers
  photomode/             Camera rig, effects drawer, LUT loader, world staging, native UI, lossless PNG capture
  ui/                    Native Frostbite Settings menu integration and Scaleform fixes
  profiler/              Opt-in standalone RivalsProfiler.asi plugin (Tracy profiler, HUD overlay, buffer viewer, and GPU/engine probes; excluded from default builds)
```

### Namespaces and Layer Boundaries

- Each directory under `src/` maps to its corresponding namespace: `ru::loader`, `ru::frostbite`, `ru::interp` (`src/interpolation/`), `ru::display`, `ru::audio`, `ru::gameplay`, `ru::input`, `ru::photomode`, `ru::ui`, `ru::profiler`, and `ru` / `ru::<service>` (`ru::hooks`, `ru::mem`, `ru::seh`, `ru::log`, `ru::events`, `ru::state`, `ru::diag`) under `src/core/`.
- Shared Frostbite definitions live in `src/frostbite/Types.h` (`namespace fb`) and `src/frostbite/Singletons.h` (`namespace ru::frostbite`).
- Prefer `ru::state` (`src/core/RuntimeState.h`) for cross-layer atomic snapshots and `ru::events` (`src/core/Callbacks.h`) for lifecycle and config hooks (Present, periodic ticks, WndProc observers, `OnConfigChanged`, render-settings sync, Stage 21 pre-transparent callbacks, clean exit) rather than adding cyclic includes between feature directories.
- CMake enforces layer boundaries both via separate static libraries (`ru_core_base`, `ru_core`, `ru_d3d11_util`, `ru_rhi`, `ru_frostbite`, `ru_gameplay`, `ru_input`, `ru_audio`, `ru_interpolation`, `ru_window`, `ru_render`, `ru_ui`, `ru_photomode`) and via the `ru_check_layers` build target (`cmake/CheckLayerBoundaries.cmake`), which checks every `#include` under `src/` against the target DAG on each build. Keep `ru_core_base`/`ru_core` free of upward includes and keep `ru_frostbite` free of feature-layer includes.
- Keep shipping feature code free of `RU_TARGET_PROFILER` guards and Tracy includes. The opt-in `RivalsProfiler.asi` plugin links `ru_core_base` and `ru_d3d11_util` directly (compiled once, with no duplicate source list) and attaches to `RivalsUnleashed.asi` at runtime through the C-ABI bridge in `src/core/ProfilerBridge.h` (implemented in `src/loader/ProfilerBridge.cpp`), or runs standalone on vanilla `NFS14.exe` when `RivalsUnleashed.asi` is absent.
- Keep `src/profiler/` (using `src/profiler/ProfilerHostClient.h`), `ru_core_base`, and `ru_d3d11_util` decoupled from `Config` and other feature libraries.

## Development Setup and Building

### Requirements

- Windows 10/11 (x64)
- CMake 3.20 or newer
- Visual Studio 2022 (MSVC v143+ x64 toolset with C++23 support)

### Shipping Targets

Configure and build the default `rivals_unleashed` target, which builds `dinput8.dll` and `Scripts/RivalsUnleashed.asi` and stages `ReadMe.txt`, `Scripts/RivalsUnleashed.ini`, and `Licenses/` into `build/Release/` (with `.lib`, `.exp`, and `.pdb` intermediates placed in `build/intermediates/Release/`):

```powershell
cmake -B build -A x64
cmake --build build --config Release
```

Release builds compile with `/W4 /EHsc /MP /Zc:threadSafeInit- /O2 /Gy /Gw /GL` and link with `/LTCG /OPT:REF /OPT:ICF`. Keep builds warning-free at `/W4`.

### Opt-In Profiler Target

`CMakeLists.txt` defines one `EXCLUDE_FROM_ALL` top-level profiler target (`profiler`) so default shipping builds carry zero profiler code or overhead. Building it builds `rivals_unleashed` as well and adds `Scripts/RivalsProfiler.asi` and `Licenses/Tracy-BSD-3-Clause.txt` to `build/Release/`:

```powershell
cmake --build build --config Release --target profiler
```

### Local Testing Deployment

Copy the contents of `build/Release/` into your Need for Speed: Rivals directory next to `NFS14.exe` (or copy only `Scripts/` when using an existing ASI loader). Runtime diagnostics are written to `RivalsUnleashed.log` next to `RivalsUnleashed.asi` (or `RivalsProfiler.log` next to `NFS14.exe` when running `RivalsProfiler.asi` standalone without `RivalsUnleashed.asi`); set `LogLevel = Debug` under `[Diagnostics]` while diagnosing hooks or startup issues.

## Hooking, Patching, and Runtime Safety

### Reachability and Binary Verification

- **Confirm live reachability before writing code.** Verify that any target virtual address, vtable slot, or branch in `NFS14.exe` is actually reached during gameplay. Do not hook dead code, uninstantiated engine leftover classes, or branches never entered by shipped game data.
- **Verify `.pdata` bounds and instruction bytes before every mutation.** Use `ru::hooks::VerifyFunctionPdata`, `VerifyFunctionPdataContaining`, `VerifyPrologueBytes`, `VerifyFunctionPdataAndPrologue`, `ru::mem::PatchBytesVerified`, and `PatchVtableSlotVerified`. If a check fails, log a warning and skip the patch cleanly rather than corrupting memory.
- **Always install mod hooks through `ru::hooks`, never raw `safetyhook::*::create`.** Use `ru::hooks::HookTransaction` for multi-site installs (inline hooks, mid-hooks, vtable patches, byte patches) and `ru::hooks::InstallInlineHook*` / `InstallMidHook*` for standalone single-site hooks. These helpers enforce `StartDisabled -> assign -> enable` race safety on inline hooks, wrap mid-hook detours through `ru::events::WrapMidHookIfObserved`, and register installed hooks with the profiler callback layer (only internal profiler probes under `src/profiler/` bypass `ru::hooks`, via `InstallChainedInlineHook` / `InstallChainedMidHook`, so they do not recursively instrument themselves). Call `HookTransaction::Commit()` once all entries succeed: destroying an uncommitted `HookTransaction` rolls back all applied entries in reverse order, and `Commit()` is also where `ru::events::NotifyHookInstalled` fires for inline, mid, and vtable hooks in profiler builds.
- **Observe `HookTransaction` limits and verification behavior.** `HookTransaction` supports up to `kMaxEntries` (32) entries and up to 32 bytes per `AddBytePatchVerified`. Unlike `AddInlineVerified` and `InstallInlineHookVerified` (which check both `.pdata` bounds and prologue bytes), `AddMidVerified`, `InstallMidHookVerified`, and `AddBytePatchVerified` only verify instruction bytes; pair mid-hooks and code byte patches with `ru::hooks::VerifyFunctionPdataContaining(...)`. `AddVtablePatch` swaps the slot without checking its previous pointer, so verify the expected vtable target before calling it. Call `SetDrainCounter(...)` (single counter slot per transaction) whenever another thread could already be executing an earlier hook if a later entry triggers `Rollback()`.

### Lifecycle, Loader Lock, and Shutdown Safety

- **Respect Loader Lock and DRM unpacking.** Never install SafetyHook detours, suspend or wait on threads, or initialize subsystems inside `DllMain`. `OnProcessAttach` only performs lightweight setup and calls `ru::frostbite::InstallEarlyExecutionContextHook` (which arms early IAT hooks and a non-waited unpack watchdog); all subsystems initialize after `Core/Activation64.dll` finishes decrypting `NFS14.exe`, dispatched through the `kSubsystems` table in `src/loader/DllMain.cpp`.
- **Keep non-diagnostic background-worker subsystems at the end of `kSubsystems`.** `HangDebugger` initializes first for startup stall/crash coverage, while background workers such as `DiscordRichPresence` (IPC) and `ImpulseTriggerFix` (WinRT/WGI) initialize last so hook installation completes before extra worker threads start.
- **Use `ru::NoDestruct<T>` for file-scope hooks and non-trivial globals.** The DLL is pinned via `GET_MODULE_HANDLE_EX_FLAG_PIN` and compiled with `/Zc:threadSafeInit-`. Wrapping `SafetyHookInline`, `SafetyHookMid`, `ru::SideTable`, and non-trivial file-scope containers in `ru::NoDestruct<T>` prevents CRT `atexit` / `DLL_PROCESS_DETACH` teardown races while other threads may still execute through detours. Avoid function-local non-trivial `static` variables that assume thread-safe initialization.
- **Use clean-exit callbacks instead of `DLL_PROCESS_DETACH`.** `OnProcessDetach` returns immediately on process exit. Register teardown logic via `ru::events::RegisterOnCleanExit` (triggered once on game window teardown) and check `ru::frostbite::IsGameShuttingDownSeh()` where engine state may already be tearing down.

### Concurrency, SEH, Hot-Path, and D3D11 Discipline

- **Track active hook calls when rollback or drain is needed.** Use `ru::hooks::ScopedActiveCall` for low-contention hooks and `ru::hooks::StripedCallCounter` + `ScopedStripedActiveCall` for hooks called concurrently from `JobManager` worker threads (avoids cross-core cache-line bouncing).
- **Wrap per-instance side tables in `ru::NoDestruct<ru::SideTable<Key, Value>>`.** Always hook the corresponding object destructor (or lifecycle cleanup) to call `Erase(...)` so recycled heap addresses cannot inherit stale state.
- **Guard untrusted or teardown-prone pointers with `ru::seh`.** Prefer `SafeRead*`, `IsPlausibleUserPtr`, `IsPlausibleAlignedPtr`, `ru::mem::IsRangeWithin`, `ReadableRangeCache`, and `FaultSite` + `RecordFaultFilter` / `ReportFaultOnce` (summarized at exit by `DumpFaultSummary`).
- **Keep write helpers strictly separated.** Use `ru::seh::WriteFieldSafeNoProtect` for writable runtime heap/stack objects so a bad pointer never modifies read-only code or data. Reserve `ru::seh::WriteFieldSafe` (which falls back to `VirtualProtect`) strictly for EBX/blueprint asset patching.
- **Never allocate, acquire blocking locks, call `ru::log::*`, or call `ru::seh::ReportFaultOnce` inside real-time audio DSP callbacks, inside `UnhandledExceptionFilter`, or while `HangDebugger` has suspended a thread.** Even one-shot logging in those contexts can deadlock on `g_logLock` or stall audio; use `ru::log::WriteCrashLine` inside crash handlers.
- **Keep per-frame and per-object hot loops lock-free and allocation-free.** In render, simulation, and `JobManager` hot paths, avoid heap allocations and blocking locks, and gate any diagnostic logging to one-shot or throttled warnings.
- **Follow `src/display/D3d11Helpers.h` contracts for D3D11 and HLSL work.**
  - Never add a static `d3dcompiler` link dependency. Compile shaders with `ru::display::CompileHlslShader` (dynamically resolves `d3dcompiler_47/46/43.dll` with in-memory DXBC caching) and queue them off-thread during startup via `ru::display::PrecompileHlslShaderAsync` to prevent render-thread shader hitches.
  - Save and restore PS/CS constant buffers using `ru::display::SavedConstantBuffers<N>` so Frostbite's D3D11.1 dynamic constant-buffer slices (`FirstConstant` / `NumConstants`) are preserved; call `.Release()` explicitly after restoring (it is intentionally trivially destructible for SEH functions).
  - Release COM interfaces with `ru::mem::SafeRelease`, handle swapchain resize and teardown cleanly, and preserve Frostbite's `ReadOnlyDepthEnable` and render-target state contracts.

## Adding a Subsystem or Configuration Option

### Adding a Subsystem

1. Add `<SubsystemName>.h` and `<SubsystemName>.cpp` under the appropriate `src/<layer>/` directory using the layer's namespace.
2. Expose a clear entry point matching the filename (for example, `Install<SubsystemName>()`).
3. Add the `.cpp` file to its corresponding layer static library (for example, `ru_frostbite`, `ru_gameplay`, or `ru_render`) in `CMakeLists.txt`.
4. Register the subsystem in `kSubsystems` inside `src/loader/DllMain.cpp` under the matching `InitPhase` in dependency order (`kSubsystems` monotonicity is checked by `static_assert`; non-diagnostic background-worker subsystems belong in `InitPhase::BackgroundWorkers`).
5. If registering new global callbacks in `ru::events`, check the fixed capacities in `src/core/Callbacks.cpp` (registrations past capacity are ignored).
6. Prefix all `ru::log::*` calls with the module filename (for example, `RawInputFix: ...`).
7. Update [CHANGES.md](CHANGES.md), including the subsystem count in Section 1.1 if adding or removing an entry in `kSubsystems`.

### Adding a Configuration Option

1. Add the field and shipped default initializer to `ru::Config` in `src/core/Config.h` (`Config::GetShippedDefaults()` returns `Config{}`). Keep stock-incompatible extended tiers in `RivalsUnleashed.ini`, not Frostbite profile save data.
2. Add parsing, validation, and serialization in `src/core/Config.cpp`. Invalid values must log a warning and fall back to the default without breaking startup, and saving must preserve existing user formatting, line endings, and comments.
3. Document the key and valid values in `config/RivalsUnleashed.ini` (keep CRLF line endings).
4. Include the option in the startup summary log in `InitializeAllSubsystems()` inside `src/loader/DllMain.cpp`.
5. If the option controls Frostbite runtime settings containers, enforce it in `src/frostbite/EngineSettings.cpp` so Lua/console/settings flushes cannot revert it.
6. If the option belongs in the in-game menus, wire it into `src/ui/SettingsMenu*.cpp` and `src/ui/SettingsMenuInternal.h` as needed.
7. Update [CHANGES.md](CHANGES.md) (and [README.md](README.md) if it is a headline feature or sample INI option).

## Coding Style and Conventions

- **License headers**: Include an SPDX header at line 1 of every source and build file: `// SPDX-License-Identifier: MIT` for `.h`, `.cpp`, `.in`, and `.rc` (followed by `#pragma once` in headers), `; SPDX-License-Identifier: MIT` for `.def`, and `# SPDX-License-Identifier: MIT` for `CMakeLists.txt`.
- **Standard and warnings**: Use C++23 (`CMAKE_CXX_STANDARD 23`). Do not introduce `/W4` warnings. Wrap third-party includes (`<safetyhook.hpp>`, `<Zydis.h>`, `<tracy/Tracy.hpp>`) in `#pragma warning(push, 0)` / `#pragma warning(pop)`.
- **Naming**:
  - Files, types, functions, and namespaces: `PascalCase` for files, types, and functions (lowercase for namespaces), using consistent acronym casing (`Ui`, `Fx`, `Dx11`, `Vt`, `Gtao`, `Dof`, `SmaaT2x`, `EaAudioCore`, `ArOverlay`).
  - Constants: `kPascalCase` (`kAddr...`, `kSig...`, `kOff...`).
  - Globals and members: `g_camelCase` for file-scope globals, `m_camelCase` for class members, `camelCase` for locals and parameters.
  - Hook detours: `Hooked_<Name>` for inline/vtable detours; `On<Event>` for mid-hooks and callbacks.
  - Internal linkage: put `.cpp`-local definitions in an anonymous `namespace { ... }`; use `detail` for internal helpers shared across headers within a subsystem.
  - Log prefixes: match the source filename (`<ModuleName>: ...`).
- **Comments**: Keep comments strictly ASCII, concise, and factual. For every hook or byte patch, document the verified `NFS14.exe` address, `.pdata` range, relevant registers/offsets, and the root cause being fixed.
- **Line endings (`.gitattributes`)**: Use LF for source, build, config-meta, and Markdown files (`.c`, `.cpp`, `.h`, `.hpp`, `.in`, `.def`, `.rc`, `.md`, `CMakeLists.txt`, `LICENSE`, `.gitignore`, `.gitattributes`). Keep `*.ini` files CRLF for Windows Notepad compatibility, and treat `*.webp` as binary.
- **Third-party code and datasets**: Any new vendored library or derived dataset must have an MIT-compatible license. Preserve upstream license files under `external/` and add attribution in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for shipped or derived third-party components.

## Testing and Verification

Because Rivals Unleashed patches the retail `NFS14.exe` executable at runtime, there is no standalone automated unit-test suite. Validate every change with both build checks and live in-game testing:

1. **Clean Release build**: Build the default `rivals_unleashed` target (`dinput8.dll` and `Scripts/RivalsUnleashed.asi`) in Release with zero new `/W4` or linker warnings. If you modified `src/profiler/`, `src/loader/`, `src/core/ProfilerBridge.h`, `src/display/D3d11Helpers.cpp`, any display header bridged to the profiler, `src/core/NoDestruct.h`, `src/core/Version.h.in`, or any file in `ru_core_base` (`Callbacks`, `Logger`, `Memory`, `SehMemory`, `HookTransaction`, `RuntimeState`), build `--target profiler` too.
2. **Clean startup and logs**: Launch `NFS14.exe` and inspect `RivalsUnleashed.log` (at `Info` and `Debug` levels) for signature mismatches, skipped hooks, or SEH faults.
3. **30 FPS and high-FPS parity**: Test at `MaxFps = 30` alongside high-FPS play (such as `60`, `120+`, or uncapped) whenever touching timing, interpolation, physics, cameras, particles, or audio.
4. **State transitions and teardown**: Exercise Hideout/Command Post, FreeDrive, Pursuit/Interceptor events, Alt-Tab and window-mode switches, Photo Mode, and clean game exit (confirm no shutdown hangs and no unexpected `DumpFaultSummary` warnings).
5. **Measured performance**: For optimization PRs, measure before and after with the opt-in `profiler` target (`Scripts/RivalsProfiler.asi` attached to `RivalsUnleashed.asi` vs. standalone on vanilla `NFS14.exe`) or repeatable frame-time captures rather than relying on subjective feel.

## Commits, Pull Requests, and Issue Reports

### Commit Messages

Use Conventional Commits with lowercase type and subsystem scope:

```text
fix(physics): include layer 5 in Client vehicle shadow chassis filter
perf(enlighten): scale radiosity defer budget and pace sector albedo sync
feat(profiler): add mesh flush, shader solution, and Enlighten radiosity probes
refactor(hooks): unify inline and mid hook creation through HookTransaction helpers
docs: update subsystem count in CHANGES.md
chore: bump version to 1.5.1
```

Keep commit subjects plain, imperative, and self-contained.

### Pull Requests

- Keep each PR focused on one bugfix, optimization, or feature; avoid unrelated formatting churn.
- Explain the root cause and fix clearly. For engine hooks or byte patches, include the targeted `NFS14.exe` functions/addresses, how live reachability was confirmed, and what scenarios were tested in-game.
- Update [CHANGES.md](CHANGES.md) for user-visible fixes, optimizations, or features, and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) if adding shipped or derived third-party code or data.
- Clearly note if AI tools were used in preparing the contribution (consistent with the project disclosure in [README.md](README.md)).

### Bug Reports and Feature Requests

When opening a bug report, include:

- Binary used (`dinput8.dll` or `RivalsUnleashed.asi`) and release version or commit hash
- Game distribution (Steam, EA App) and any Frosty mods or overlays (RTSS, Special K, ReShade, etc.)
- Windows version, GPU model and driver version, display resolution/refresh rate
- Reproduction steps, whether it happens in Single-Player, AllDrive, or both, and whether it still reproduces at `MaxFps = 30`
- Your `RivalsUnleashed.ini` and `RivalsUnleashed.log` (for stalls or crashes, keep `HangWatchdog = true` and set `LogLevel = Debug` under `[Diagnostics]`)

For feature requests, describe the use case clearly and confirm it fits within the scope and non-goals above.

## Versioning and Releases

- **Single source of version metadata**: Bump `project(RivalsUnleashed VERSION <major>.<minor>.<patch> ...)` and `RU_VERSION_PRERELEASE` (empty for stable releases, or a suffix such as `"rc1"` for prereleases) in `CMakeLists.txt`. Configuring CMake generates `build/generated/core/Version.h` (under `${CMAKE_CURRENT_BINARY_DIR}`) from `src/core/Version.h.in`, which feeds the PE version resource in `src/loader/Version.rc`, startup logs in `src/loader/DllMain.cpp`, and PNG metadata in `src/photomode/PhotoModeCapture.cpp`.
- **Release documentation**: Keep [CHANGES.md](CHANGES.md) up to date with every user-visible fix, optimization, or feature before tagging a release (`v<major>.<minor>.<patch>`, or `v<major>.<minor>.<patch>-<prerelease>` for prereleases), and update [README.md](README.md) or `config/RivalsUnleashed.ini` when user-facing options change.
- **Shipped release artifacts**: Release packages ship the default `rivals_unleashed` Release outputs (`ReadMe.txt`, `dinput8.dll`, `Scripts/RivalsUnleashed.asi`, `Scripts/RivalsUnleashed.ini`, and `Licenses/`). Keep `Scripts/RivalsProfiler.asi` and `Licenses/Tracy-BSD-3-Clause.txt` from the opt-in `profiler` target out of releases.

## License

By contributing to Rivals Unleashed, you agree that your contributions will be licensed under the [MIT License](LICENSE).
