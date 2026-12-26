<p align="center">
  <img src="assets/logo.webp" alt="Rivals Unleashed" width="400">
</p>

<p align="center">
  A standalone, Frosty-free x64 framerate unlocker, full-scene frame interpolator, native settings and graphics expansion, audio restoration, and display/input stability suite for <strong>Need for Speed: Rivals</strong>.
</p>

## Features

- **Framerate Unlock**: Unlocks the 30 FPS limit while keeping the simulation locked at 30 Hz, so physics, pursuit timers, EMP lock-ons, multiplayer session timing, and AI remain 100% authentic.
- **Frosty-Free**: Applies all fixes at runtime without modifying game files, avoiding Frosty Mod Manager altogether while keeping compatibility with Frosty mods.
- **Native Single-Player Pause**: Finally, the pause menu actually pauses the game while in Single-Player (automatically disabled in AllDrive).
- **Input & Controller Improvements**: Fixes stale controls after Alt-Tabbing, makes the stick deadzone adjustable (`0%` to `30%`), and restores Xbox **Impulse Triggers** using the rules from *Need for Speed Unbound*.
- **Faster Boot & Loading**: Makes the intro skippable by pressing any key (plus an optional `Skip Intro` setting that skips it instantly without a key press). Also unlocks bundle decompression during loads and boosts texture/mesh streaming queues; significantly reducing load times.
- **Rendering Upgrades & Optimizations**: Improves visual presentation in meaningful ways, such as:
  - **Anti-Aliasing**: Restores the hidden `SMAA` and `SMAA T2x` options. Also significantly optimizes large portions of both methods.
  - **Resolution Scaling**: Fixes and exposes resolution scaling. Enjoy supersampling (or upscaling!) without breaking the AR HUD.
  - **Shadows & Lighting**: A new `Unleashed` option with bespoke PCSS at 1.5x sun shadow resolution and doubles the resolution of spot shadows.
  - **Reflections, Auto-Exposure & Tonemapping**: Adds a new `Unleashed` reflection tier at twice the resolution, bespoke auto-exposure, plus optional **AgX** and **GT7** tonemappers without extra overhead.
  - **HBAO Full & VBAO**: Unlocks the hidden `HBAO Full` and adds `VBAO` as an optional AO method. VBAO provides significantly higher visual quality while being almost twice as fast as HBAO Full.
  - **7-Blade Bokeh Depth of Field**: Replaces vanilla DoF across gameplay, garages, crashes, cutscenes, and Photo Mode with a bespoke DoF shader featuring advanced autofocus and 7-blade aperture bokeh, all without foreground edge bleed.
  - **Reflex & Anti-Lag 2**: Reduces input latency and provides smarter framerate capping with the help of driver-level frame limiter. Only exposed in PC Settings if the hardware supports it.
  - **Display Modes**: Native `Borderless` and `Windowed` modes fixing Alt-Tab freezes and related crashes, with proper background frame throttling. Also adds High-DPI awareness for 4K displays and DXGI Flip Model for smoother presentation and lower latency.
  - **Performance Optimizations**: Reduces cubemap rendering frequency to 3 faces/frame with parallax reprojection. Fixes `ReadOnlyDepthEnable` (eliminating the redundant post-G-buffer depth copy) and adds far-cascade CSM caching (C2/C3).
- **Photo Mode & Quick Snapshot**: Bespoke photo suite built with native Frostbite UI. Tap `F2`/`L3` for a Quick Snapshot; hold to enter Photo Mode, featuring:
  - **Optical Compass & Crosshair**: Compass on top with quick focal length, aperture, and focus mode reference. Complemented by a crosshair featuring an artificial horizon and a focus reticle right in the middle.
  - **Orbit & Free-Fly Cameras**: Two camera modes, both featuring roll, 11 prime focal lengths (`14mm` to `200mm`), aperture control (`f/1.4` to `f/22`), as well as `Auto`, `Car`, and `Manual` focus modes.
  - **20 Built-In Color Filters**: Read from the game itself at startup, all with adjustable strength.
  - **Picture Tweaks**: Exposure, bloom, vignette, film grain, chromatic aberration, lens flare, and color/tint controls.
  - **Simulation Control**: Pause time (only in *Single-Player*), use slow-motion, change time of day, and even play weather particle effects.
  - **Car Control**: Change car wetness, toggle driver visibility, turn headlights/brakes/hazards/cop sirens on or off, and change the active aero/airbrake states to your heart's content.
  - **Useful Extras**: Line up your shot with composition guides (`Rule of Thirds`, `Golden Ratio`, `2.39:1`, `4:5`) and capture lossless PNGs at up to `200%` resolution scale with optional cropping to active composition guides.
- **Vanilla Stability & Bug Fixes**: Fixes most of the bugs you've been annoyed by:
  - **Event Launcher Fix**: Fixes Hot Pursuit and Interceptor events failing to start or immediately aborting.
  - **Hideout & Driving Camera Fixes**: Fixes vanilla camera sweeps snapping to world origin while browsing settings, plus a plethora of landing/bounce and camera shake bugs.
  - **Particle, Physics & Slow-Mo Fixes**: Keeps particle lifetimes, turbulence, and bounds accurate above 30 FPS, and fixes slow-motion suspension bounce, weapon impulse scaling, contact shove decay, and AI wheel spin.
  - **Save Hardening**: Fixes some rare save corruptions and adds `.backup` save recovery.
  - **Settings UI Polish**: Smooth top-to-bottom entrance cascade animations (fixing vanilla Audio's hidden-row freeze and offscreen scrolled-row flash gradients) and cleaner option descriptions.
  - **Open-World Streaming & Crash Fixes**: Initializes terrain virtual texture cascades and streaming Enlighten GPU atlases, caps terrain patch slots, guards `CasBundleCache`, `TextureStreamingManager`, `MeshStreamingManager`, `GenericEntityRenderer`, Havok TOI/velocity, Scaleform, `EAAudioCore`, and `bfx::RemoveResource` against overflows/crashes, and upgrades Scaleform glyph caching for 4K UI.
- **Audio Fixes & Improvements**: Drive without your ears bleeding via:
  - **Engine & Spatial Audio Fixes**: Fixes engine and NOS audio effects, tire and surface sounds, tunnel/guardrail echoes, and traffic pass-bys above 30 FPS. Also corrects high-FPS audio filter and delay timing.
  - **Headphone Binaural Virtual Surround**: Replaces the game's broken `Headphones` option with a custom binaural DSP engine (inspired by *Unbound*), routing music, voiceovers, UI sounds, and cinematics through cleanly without coloration.
  - **LFE Sub-Bass Fix**: Fixes vanilla's misrouting of subwoofer effects to the rear-left speaker instead of the LFE channel, restoring proper subwoofer output in 5.1/7.1 Surround modes.
- **Native Frostbite Settings Menu Integration**: Expands the in-game menus with new options and restores hidden settings:
  - **PC Settings**: Restores all hidden quality settings, complemented by new `Unleashed` tiers for some, along with QoL additions such as the exposed **Borderless** option.
  - **Audio Settings**: Restores the **Master Volume** slider and mixing modes (`Stereo`, **`Headphones`**, `5.1 Surround`, `7.1 Surround`).
  - **Game Settings, Controls & Extras**: In-game controls for Rivals Unleashed's gameplay and input options, updated controller and keyboard binding screens, plus a little something to top it all off in *Extras*.
- **Discord Rich Presence**: Shows your live Redview County activity, faction, current car, and nearby player count on Discord.
- **Built-In Diagnostics**: Non-invasive 4-second frame-stall and crash stack unwinder logging to `RivalsUnleashed.log`.
- **Flexible Deployment**: Ships with a minimal `dinput8.dll` ASI loader that loads `Scripts/RivalsUnleashed.asi`, or copy only `Scripts/` if you already use another ASI loader.

*For an exhaustive technical list of every change and patch in the mod, see [CHANGES.md](CHANGES.md).*

## Screenshots

<table>
  <tbody>
    <tr>
      <td align="center" width="50%">
        <img src="assets/screenshots/photo-mode.jxl" alt="Photo Mode" width="100%">
        <br>
        <strong>Photo Mode</strong>
      </td>
      <td align="center" width="50%">
        <img src="assets/screenshots/game-settings.jxl" alt="Game Settings" width="100%">
        <br>
        <strong>Game Settings</strong>
      </td>
    </tr>
  </tbody>
  <tbody>
    <tr>
      <td align="center" width="50%">
        <img src="assets/screenshots/audio-settings.jxl" alt="Audio Settings" width="100%">
        <br>
        <strong>Audio Settings</strong>
      </td>
      <td align="center" width="50%">
        <img src="assets/screenshots/pc-settings.jxl" alt="PC Settings" width="100%">
        <br>
        <strong>PC Settings</strong>
      </td>
    </tr>
  </tbody>
</table>

## Installation

1. Build or download the release package, which contains:
   - `dinput8.dll` (minimal DirectInput8 proxy and ASI loader)
   - `Scripts/RivalsUnleashed.asi` (mod plugin)
   - `Scripts/RivalsUnleashed.ini` (configuration file)
   - `ReadMe.txt` and `Licenses/`
2. Copy those files into your **Need for Speed: Rivals** installation directory (next to `NFS14.exe`). If you already use another ASI loader, copy only the `Scripts/` folder.
3. Customize `Scripts/RivalsUnleashed.ini` if desired (or configure options directly in the in-game Settings menus) and launch the game normally (Steam, EA App, or Frosty).

## Configuration Sample (`RivalsUnleashed.ini`)

See [config/RivalsUnleashed.ini](config/RivalsUnleashed.ini) for the full documented template. Key options include:

```ini
[Framerate]
; Target render framerate limit (vanilla default is 30 FPS):
;  -1 = Automatically match active display refresh rate (recommended)
;   0 = Unlimited framerate (uncapped)
;  >= 30 = Custom framerate cap (e.g., 30, 60, 120, 144, 165, 240)
MaxFps = -1

; Vertical Sync (true / false, default true):
;   true  = VSync On
;   false = VSync Off in menus and gameplay
VSync = true

...

[DisplayAndInput]
; Display window mode:
;   windowed   = Centered desktop window with standard title bar and borders
;   borderless = Frostbite native borderless fullscreen on your active monitor
;                to prevent Alt-Tab freezes and DXGI_ERROR_DEVICE_REMOVED crashes
;   fullscreen = Exclusive fullscreen display mode
WindowMode = borderless

...

; Drives Xbox controller Impulse Triggers effects via WGI using the official
; XBSXRumbleConfigAsset/PS5RumbleConfigAsset trigger rules from NFS Unbound
; (20% trigger gate, longitudinal tire slip, gearshift pulse) (true / false).
EnableImpulseTriggers = true

...

[Graphics]
; Post-process anti-aliasing mode:
;   none       = Disable post-process anti-aliasing
;   fxaalow    = Frostbite FXAA Low (INI power-user option)
;   fxaamedium = Frostbite FXAA Medium (INI power-user option)
;   fxaa       = Frostbite FXAA High
;   smaa       = Subpixel Morphological AA 1x (recommended)
;   smaat2x    = SMAA T2x with depth reprojection & temporal clamping
AntiAliasing = smaa

; Internal 3D render resolution (50 to 150, default 100) with bilinear-sinc resampling
; while keeping HUD and menu elements crisp at native size.
ResolutionScale = 100

...

[Gameplay]
...

; Automatically skips the startup boot logo and opening intro video before the
; title screen without touching Career/story cutscenes (true / false).
SkipIntro = false

; Pauses gameplay simulation, timers, AI, physics, and world audio when opening
; the Pause Menu while driving in Single-Player mode, keeping the Pause Menu,
; Map, Settings, and menu sound effects fully responsive (true / false).
SinglePlayerPause = true

...
```

## Diagnostics

Runtime logs are written to `RivalsUnleashed.log` next to `RivalsUnleashed.asi` according to `LogLevel` (`Off`, `Error`, `Warn`, `Info`, or `Debug` under `[Diagnostics]`; default `Info`). Stall and crash stack traces are written on an unexpected stall or crash whenever `HangWatchdog` is enabled.

## Building from Source

### Requirements
- Windows 10/11 (x64)
- CMake 3.20 or newer
- Visual Studio 2022 (MSVC v143+ x64 toolset with C++23 support)

### Build Steps

```powershell
cmake -B build -A x64
cmake --build build --config Release
```

The default `rivals_unleashed` target stages `ReadMe.txt`, `dinput8.dll`, `Scripts/RivalsUnleashed.asi`, `Scripts/RivalsUnleashed.ini`, and `Licenses/` under `build/Release/`. To also build the opt-in Tracy profiler plugin (`Scripts/RivalsProfiler.asi` and `Licenses/Tracy-BSD-3-Clause.txt`), run:

```powershell
cmake --build build --config Release --target profiler
```

## License and Disclosures

Licensed under the **MIT License**. See [LICENSE](LICENSE) for full text and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party attributions (`SafetyHook`, `Zydis`, `SADIE II / OpenAL Soft`, and `Brawltendo/NFS-Rivals-Framerate-Unlocker`). AI tools were used in this project.
