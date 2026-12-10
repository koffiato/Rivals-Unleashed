<p align="center">
  <img src="assets/logo.webp" alt="Rivals Unleashed" width="400">
</p>

<p align="center">
  A standalone, Frosty-free x64 framerate unlocker, full-scene frame interpolator, native settings and graphics expansion, audio restoration, and display/input stability suite for <strong>Need for Speed: Rivals</strong>.
</p>

## Features

- **Framerate Unlock (30 Hz Physics + Variable Render FPS)**: Keeps simulation locked at 30 Hz so physics, pursuit timers, EMP lock-ons, multiplayer session timing, and AI remain 100% authentic, while unlocking render framerate to match your display or preference.
- **Frosty Mod Manager Not Required**: Dynamically rewires Frostbite `DataBusData` `PropertyConnection` fields in memory at runtime while remaining compatible if launched alongside Frosty mods.
- **Full-Scene Render Interpolation**: Smoothly interpolates player and replicated AI/MP vehicles, wheels, lights/sirens, traffic flares, tire VFX, active aero spoilers/airbrakes, driver skeleton poses (`Ant.ForcePoseUpdate`), per-instance `CinebotCamera` shots (including clean Look Back snaps), 3D AR/HUD elements (including Speed Camera tags and the AllDrive map ring), weapon reticles, map cursor friction, helicopters, projectiles, and procedural world animations.
- **Framerate-Independent Scene Motion Blur**: Fixes vanilla's high-FPS motion blur collapse (where velocity scaled down as `30 / FPS` and lost 8-bit precision before quantization) to restore authentic 30 FPS motion blur length at any framerate while preserving native radial vignette edge blur.
- **7-Blade Bokeh Depth of Field**: Replaces vanilla's depth of field across gameplay, Hideout transitions, cutscenes, and Photo Mode with clean near-and-far 7-blade aperture bokeh and no foreground edge bleed.
- **Photo Mode & Quick Snapshot**: Bespoke photo suite built with native Frostbite UI. Tap `F2` (rebindable in Controls) or `L3` for a Quick Snapshot; hold to enter Photo Mode featuring:
  - Optical compass, artificial horizon, spot-focus reticle, and HUD/AR/waypoint hiding.
  - Orbit and Free-Fly cameras with world collision, camera roll, configurable mouse sensitivity, 11 prime focal lengths (`14mm` to `200mm`), aperture control (`f/1.4` to `f/22`), and auto or manual spot focus.
  - 20 built-in color filters (LUTs) with adjustable strength, exposure (`-3.0` to `+3.0 EV`), tonemapper presets, bloom, vignette, film grain, chromatic aberration, lens flare, color/tint controls, rolling-shot motion blur, and an option to hide damage/EMP/NOS screen effects.
  - Simulation pause (with automatic live-session fallback in multiplayer), slow-motion, time of day, weather, car wetness, driver visibility, headlights/brakes/hazards/cop sirens, live-detected active aero/airbrake controls (probed directly from each vehicle's `ClientAnimationComponent`, gating `Airbrake Full` to cars with wired airbrakes and hiding the row on non-aero cars), and composition guides (`Rule of Thirds`, `Golden Ratio`, `2.39:1`, `4:5`).
  - Lossless PNG capture at up to `200%` resolution scale, automatic aspect-ratio cropping to active composition guides (`PhotoModeCropToGuide`), full SMAA T2x support, and embedded EXIF camera metadata.
  - Saves to the vanilla `Documents\Ghost Games\Need for Speed(TM) Rivals\Screenshots` folder.
- **Native Frostbite Settings Menu Integration**: Expands the in-game menus with live apply, two-way `RivalsUnleashed.ini` persistence, and `Reset to Default` honoring shipped defaults:
  - **PC Settings**: VSync, Limit FPS (including an automatic VRR cap), **Resolution Scale** slider (with fixed AR overlays, health bars, and checkpoints), native **Anti-Aliasing** (`FXAA`, `SMAA`, `SMAA T2x`), **Graphics Presets**, and unlocked **Texture**, **Mesh**, **Terrain**, and **Undergrowth** quality options, plus **HBAO Full**.
  - **Audio Settings**: Restored **Master Volume** slider and **Speakers** mixing modes (`Stereo`, **`Headphones`**, `5.1 Surround`, `7.1 Surround`).
  - **Game Settings, Controls & Extras**: In-game controls for Rivals Unleashed's gameplay and input options, updated controller and keyboard binding screens, plus a little something to top it all off in Extras.
- **Intro Skip Controls**: Makes startup boot logos and opening intro videos skippable by pressing any key, plus an optional instant intro skip (`SkipIntro`, off by default) that leaves Career/story cutscenes untouched.
- **Vanilla Stability & UI/Camera Fixes**:
  - **Terrain Virtual Texture Fix**: Initializes terrain indirection cascade origins/mips and prevents vanilla VT pool exhaustion that causes blurry/corrupted mountain textures and streaming crashes during long sessions.
  - **AI Pathfinding Crash Fix**: Guards `bfx::RemoveResource` navigation mesh unloading to eliminate vanilla open-world streaming crashes.
  - **Event Launcher Fix**: Fixes Hot Pursuit and Interceptor events failing to start or immediately aborting.
  - **Hideout Menu Camera Fix**: Fixes vanilla `Cinebot` camera sweeps restarting or snapping to world origin when backing out of Settings or Profile/Autolog submenus.
  - **Settings UI Polish**: Smooth top-to-bottom entrance cascade animations (fixing vanilla Audio's hidden-row freeze and offscreen scrolled-row flash gradients) and cleaner option descriptions.
- **Audio Fixes and Improvements**:
  - **Standalone Ginsu Engine Audio Fix**: Dynamically scales the `GinsuPlayer` synthesizer slew rate and clamps sample buffers so every car's engine and NOS audio works cleanly at high FPS without custom sound bundles.
  - **High-FPS Spatial & Surface Audio**: Smooths 3D camera audio positioning, per-wheel tire/surface sounds, roadside/tunnel reflections, and high-FPS traffic passby triggers above 30 FPS.
  - **Headphone Binaural Virtual Surround**: Replaces the game's broken `HrtfEncoder` with a custom binaural DSP engine (inspired by *Unbound*), routing stereo audio (Music, UI/HUD, Cinematics, VO) through cleanly without coloring.
  - **LFE Sub-Bass Fix**: Fixes vanilla's misrouting of subwoofer effects to the rear-left speaker (`ch5`) instead of the LFE channel (`ch7`), restoring proper subwoofer output in 5.1/7.1 Surround modes.
- **Display & Input Hardening**:
  - **Native Borderless Fullscreen**: Borderless and windowed display support (fixing Alt-Tab freezes and `DXGI_ERROR_DEVICE_REMOVED` crashes) and Per-Monitor V2 High-DPI awareness for 1440p/4K displays.
  - **Stick Deadzone**: Adjustable from `0%` to `30%` (vanilla default: `22%`), supporting modern deadzone-free controllers.
  - **Keyboard Input Hardening**: Automatically reacquires keyboard input after Alt-Tab, fixes stale input, and mutes controller vibration and Impulse Trigger rumble while driving on keyboard.
  - **DXGI Flip Discard**: Modernizes DirectX 11 presentation with DXGI Flip Model and a shorter frame queue for smoother borderless fullscreen and lower input lag.
  - **Reflex & Anti-Lag 2**: Reduces input latency and provides smarter framerate capping with a driver-level limiter when `MaxFps` is set. Only exposed in PC Settings if the hardware supports it.
- **Impulse Triggers**: Restores Xbox Impulse Trigger haptics by porting official `XBSXRumbleConfigAsset`/`PS5RumbleConfigAsset` trigger rules and constants from *Need for Speed Unbound*.
- **Discord Rich Presence**: Shows your live Redview County activity, faction, current car, and nearby player count on Discord, connecting and reconnecting automatically if Discord starts or restarts mid-game.
- **Faster Loading Screens**: Unlocks a 20 ms CAS bundle decompression slice during loads (vs. vanilla's 3 ms slice that sits idle 91% of each 30 FPS frame), boosts pending texture/mesh streaming queues, removes artificial 300 ms fade hold timers, and yields synchronous poll loops.
- **Native Single-Player Pause**: Freezes gameplay simulation, event/pursuit/cooldown timers, physics, AI, world audio, and controller rumble when opening the pause menu while in Single-Player (automatically disabled in AllDrive multiplayer and Hideouts).
- **Built-In Diagnostics**: Non-invasive 4-second frame-stall & crash `.pdata` stack unwinder (`HangWatchdog`) logging to `RivalsUnleashed.log`, plus a standalone `tools/AttachDebugger.ps1` live thread inspector.
- **Flexible Deployment**: Builds as `dinput8.dll` (recommended), or `RivalsUnleashed.asi` if you want to use it with other mods.

## Installation

1. Build or grab **one** of the x64 release binaries:
   - `dinput8.dll` (recommended)
   - `RivalsUnleashed.asi` (for ASI loaders)
2. Copy your chosen binary and `RivalsUnleashed.ini` into your **Need for Speed: Rivals** installation directory (next to `NFS14.exe`).
3. Customize `RivalsUnleashed.ini` if desired (or configure options directly in the in-game Settings menus) and launch the game normally (Steam, EA App, or Frosty).

## Configuration Sample (`RivalsUnleashed.ini`)

See [config/RivalsUnleashed.ini](config/RivalsUnleashed.ini) for the full documented template. Key options include:

```ini
[Framerate]
; Target render framerate limit (vanilla default is 30 FPS):
;  -1 = Automatically match active display refresh rate (recommended)
;   0 = Unlimited framerate (uncapped)
;  >= 30 = Custom framerate cap (e.g., 30, 60, 120, 144, 165, 240)
MaxFps = -1

; Vertical Sync override:
;  -1 = Use in-game VSync setting (on)
;   0 = Force VSync Off in menus and gameplay
;   1 = Force VSync On
VSync = -1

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
;   smaa       = Native Frostbite subpixel morphological SMAA 1x (recommended)
;   smaat2x    = Native SMAA T2x with FP32 depth reprojection & temporal clamping
AntiAliasing = smaa

; Internal 3D rendering resolution percentage (50 to 150, default 100) with
; Lanczos resampling while keeping HUD and menu elements crisp at native size.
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

Licensed under the **MIT License**. See [LICENSE](LICENSE) for full text and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party attributions (`SafetyHook`, `Zydis`, `SADIE II / OpenAL Soft`, and `Brawltendo/NFS-Rivals-Framerate-Unlocker`). AI tools were used in this project.
