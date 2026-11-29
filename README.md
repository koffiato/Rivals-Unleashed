# Rivals Unleashed

A standalone, Frosty-free x64 framerate unlocker, full-scene frame interpolator, audio fix, and display/input stability suite for Need for Speed: Rivals.

## Features

- **Framerate Unlock (30 Hz Physics + Variable Render FPS)**: Keeps Frostbite simulation locked at 30 Hz so physics, pursuit timers, EMP lock-ons, and AI remain 100% authentic, while unlocking render framerate to match your preferemce.
- **100% Standalone (Frosty Mod Manager is not required)**: Dynamically rewires Frostbite `DataBusData` `PropertyConnection` fields in memory at runtime, while remaining compatible if launched alongside Frosty mods.
- **Full-Scene Render Interpolation**: Smoothly interpolates vehicles, wheels, lights, tire VFX, active aero spoilers/airbrakes, driver skeleton poses, per-instance `CinebotCamera` shots, 3D AR/HUD elements, weapon reticules, map cursor friction, and world procedural mesh animations without mutating arena object sizes where avoidable.
- **Standalone Ginsu Engine Audio Fix**: Dynamically scales the `GinsuPlayer` synthesizer slew rate and clamps sample buffers in C++ so every car's engine and NOS audio works cleanly at high FPS without custom sound bundles.
- **Display & Input Hardening**: Native Frostbite borderless fullscreen (eliminating Alt-Tab freezes and `DXGI_ERROR_DEVICE_REMOVED` crashes), Per-Monitor V2 High-DPI awareness for 1440p/4K displays, and non-exclusive auto-reacquiring DirectInput8 keyboard handling.
- **Instant Offline Startup**: Automatically bypasses both dead EA server shutdown startup popups (`Error Code: 00090005`) via the native offline singleplayer sign-in flow while preserving local savegames and DLC entitlements.
- **Built-In Diagnostics**: Non-invasive 4-second frame-stall & crash `.pdata` stack unwinder (`HangWatchdog`) logging to `RivalsUnleashed.log`, plus a standalone `tools/AttachDebugger.ps1` live thread inspector.
- **Flexible Deployment**: Builds as `dinput8.dll` (recommended),  or `RivalsUnleashed.asi` if you want to use it with other mods.

## Installation

1. Build or grab **one** of the x64 release binaries:
   - `dinput8.dll` (recommended)
   - `RivalsUnleashed.asi` (for ASI loaders)
2. Copy your chosen binary and `RivalsUnleashed.ini` into your **Need for Speed: Rivals** installation directory (next to `NFS14.exe`).
3. Customize `RivalsUnleashed.ini` if desired and launch the game normally (Steam, EA App, or Frosty).

## Configuration (`RivalsUnleashed.ini`)

```ini
[Framerate]
; Target render framerate limit:
;  -1 = Automatically match active display refresh rate (recommended)
;   0 = Unlimited framerate (uncapped)
;  >= 30 = Custom framerate cap (e.g., 60, 120, 144, 165, 240)
MaxFps = -1

; Vertical Sync override:
;  -1 = Use in-game VSync setting (on)
;   0 = Force VSync Off in menus and gameplay
;   1 = Force VSync On
VSync = -1

...

[DisplayAndInput]
; Converts exclusive fullscreen into Frostbite native borderless fullscreen on
; your active monitor to prevent Alt-Tab freezes and DXGI_ERROR_DEVICE_REMOVED
; crashes (true / false).
BorderlessFullscreen = true

...

[Diagnostics]
; Writes verbose hook, reflection, and patch details to RivalsUnleashed.log
; next to NFS14.exe (true / false).
DebugLog = false

; Runs a lightweight non-invasive watchdog that logs per-thread CPU usage and
; call stacks to RivalsUnleashed.log if rendering stalls for >4 seconds or an
; unhandled crash occurs (true / false).
HangWatchdog = true

[Gameplay]
; Automatically bypasses both dead EA server shutdown startup popups (Error
; Code: 00090005) via the native offline singleplayer sign-in path (true / false).
SkipServerShutdownPopups = true
```

## Diagnostics & Live Debugging

Runtime logs are written to `RivalsUnleashed.log` next to `NFS14.exe` if desired or during an unexpected stall/crash. To inspect live thread CPU deltas, instruction pointers, and call stacks of a running `NFS14.exe` instance non-invasively (without triggering anti-debug termination):

```powershell
powershell -ExecutionPolicy Bypass -File tools\AttachDebugger.ps1 -SampleMs 500
```

## Building from Source

### Requirements
- Windows 10/11 (x64)
- CMake 3.20 or newer
- Visual Studio 2022 (MSVC v143+ x64 toolset with C++23 support)

### Build Steps

```powershell
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

## License and Disclosures

Licensed under the **MIT License** — see [LICENSE](LICENSE) for full text and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party attributions (`MinHook`, `SafetyHook`, `Zydis`, and `Brawltendo/NFS-Rivals-Framerate-Unlocker`). AI tools were used in this project.
