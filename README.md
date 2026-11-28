# Rivals-Unleashed

A native x64 framerate unlocker, interpolation suite, and quality-of-life fix for **Need for Speed: Rivals** (`NFS14.exe`).

## Features

- **Unlocked Framerate & VSync Control** — Removes the 30 FPS lock with configurable `MaxFps` and `VSync` settings.
- **Comprehensive Interpolation** — Smoothly interpolates vehicles, cameras, helicopters, projectiles, wheels, visual effects, driver animations, and UI/HUD elements above 30 FPS.
- **Ginsu Engine Audio Fix** — Corrects engine audio pitch/playback behavior at unlocked framerates.
- **Display & Input Fixes** — Supports borderless fullscreen, high-DPI scaling fixes, and keyboard input fixes.
- **Flexible Loading** — Build and deploy as `dinput8.dll`, `d3d11.dll`, or `RivalsUnleashed.asi`.

## Installation

1. Build or download one of the three loader targets:
   - `dinput8.dll` (recommended for most setups)
   - `d3d11.dll` (alternative proxy DLL)
   - `RivalsUnleashed.asi` (for use with an ASI loader)
2. Copy your chosen binary and `config/RivalsUnleashed.ini` into the **Need for Speed: Rivals** game directory (next to `NFS14.exe`).
3. Edit `RivalsUnleashed.ini` as desired.

## Configuration (`RivalsUnleashed.ini`)

```ini
[Framerate]
MaxFps = 165
VSync = 0

[Interpolation]
EnableVehicleAndCamera = true
EnableHelicoptersAndProjectiles = true
EnableUIAndHud = true
FixDriverAnimation = true

[Audio]
FixEngineAudio = true

[DisplayAndInput]
BorderlessFullscreen = true
FixHighDpiScaling = true
FixKeyboardInput = true

[Diagnostics]
DebugLog = false
```

## Building from Source

### Requirements
- Windows 10/11 (x64)
- CMake 3.20 or newer
- Visual Studio 2022 (or MSVC v143+ build tools with C++20 support)

### Build Steps

```powershell
cmake -B build -A x64
cmake --build build --config Release
```

Outputs are generated in `build/Release/`:
- `dinput8.dll`
- `d3d11.dll`
- `RivalsUnleashed.asi`

## License

This project is licensed under the **MIT License** — see [LICENSE](LICENSE) for details.
See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party attributions and licenses (MinHook, SafetyHook, Zydis, and Brawltendo's `NFS-Rivals-Framerate-Unlocker`).
