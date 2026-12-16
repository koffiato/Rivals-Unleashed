<p align="center">
  <img src="assets/logo.webp" alt="Rivals Unleashed" width="400">
</p>

<p align="center">
  A standalone, Frosty-free x64 framerate unlocker, full-scene frame interpolator, native settings and graphics expansion, audio restoration, and display/input stability suite for <strong>Need for Speed: Rivals</strong>.
</p>

## Features

- **Framerate Unlock (30 Hz Physics + Variable Render FPS)**: Keeps simulation locked at 30 Hz so physics, pursuit timers, EMP lock-ons, multiplayer session timing, and AI remain 100% authentic, while unlocking render framerate to match your display or preference.
- **Frosty Mod Manager Not Required**: Applies all blueprint rewiring, UI, visual, and audio fixes in memory at runtime with no modified game files or custom bundles, while remaining compatible if launched alongside Frosty mods.
- **Full-Scene Render Interpolation**: Smoothly interpolates player and replicated AI/MP vehicles, wheels, lights/sirens, traffic flares, tire VFX, active aero spoilers/airbrakes, driver skeleton poses (`Ant.ForcePoseUpdate`), per-instance `CinebotCamera` shots (including clean Look Back snaps), 3D AR/HUD elements (including Speed Camera tags, the AllDrive map ring, and 30 Hz HUD bars/meters), weapon reticles, map cursor friction, helicopters, projectiles, loose-part hinge flutter, and procedural world animations.
- **Framerate-Independent Scene Motion Blur**: Fixes vanilla's high-FPS motion blur collapse (where velocity scaled down as `30 / FPS` and lost 8-bit precision before quantization) to restore authentic 30 FPS motion blur length at any framerate while preserving native radial vignette edge blur, skipping static frames, and using velocity-gated adaptive sampling.
- **7-Blade Bokeh Depth of Field**: Replaces vanilla's depth of field across gameplay, Garage, Hideout transitions, crashes, cutscenes, and Photo Mode with unified thin-lens optics, car-bounded GPU autofocus, gameplay sub-pixel fast paths, and clean near-and-far 7-blade aperture bokeh without foreground edge bleed.
- **Unleashed Rendering Upgrades & Pipeline Optimizations**:
  - **VBAO**: Cosine-Weighted Visibility Bitmask Ambient Occlusion replacing Frostbite HBAO in `HbaoSystem::drawHbao` with G-buffer normals, geometric tangent-plane filtering, LDS bilateral denoising, and Jimenez multi-bounce diffuse albedo.
  - **Unleashed Shadows & Lighting**: 3072 24-bit sun CSM (350 m reach) with tiered real sun-disc PCSS, 1024 24-bit spot shadows, and faster stock 5x5 tent filtering.
  - **Unleashed Reflections, Auto-Exposure & Tonemapping**: 1024x1024 dynamic car reflection cubemaps, full-coverage FP32 compute auto-exposure metering with framerate-invariant adaptation and cut resets, plus **AgX** and **GT7** Rec.2020 HDR tonemappers fused into the 3D color-grading LUT.
  - **Lossless Frame-Time Optimizations**: Fixes `ReadOnlyDepthEnable` (eliminating the full-res post-G-buffer depth copy), adds zero-copy far-cascade CSM caching (C2/C3), amortizes dynamic cubemap rendering to 3 faces/frame with depth-guided parallax reprojection, and optimizes SMAA T2x edge detection and resolve.
- **Photo Mode & Quick Snapshot**: Bespoke photo suite built with native Frostbite UI. Tap `F2` (rebindable in Controls) or `L3` for a Quick Snapshot; hold to enter Photo Mode featuring:
  - Optical compass, artificial horizon, spot-focus reticle, and HUD/AR/waypoint hiding.
  - Orbit and Free-Fly cameras with world collision, camera roll, configurable mouse sensitivity, unculled LOD0 player car rendering, 11 prime focal lengths (`14mm` to `200mm`), aperture control (`f/1.4` to `f/22`), and `Auto`, `Car`, and `Manual` focus modes (setting Manual focus to `500m` disables DoF).
  - 20 built-in color filters (LUTs) with adjustable strength, exposure (`-3.0` to `+3.0 EV`), tonemapper presets, bloom, vignette, film grain, chromatic aberration, lens flare, color/tint controls, and rolling-shot motion blur.
  - Simulation pause (with automatic live-session fallback in multiplayer), slow-motion, time of day (live curve evaluation), weather, car wetness, driver visibility, headlights/brakes/hazards/cop sirens, live-detected active aero/airbrake controls (probed directly from each vehicle's `ClientAnimationComponent`, gating `Airbrake Full` to cars with wired airbrakes and hiding the row on non-aero cars), and composition guides (`Rule of Thirds`, `Golden Ratio`, `2.39:1`, `4:5`).
  - Lossless PNG capture at up to `200%` resolution scale, automatic aspect-ratio cropping to active composition guides (`PhotoModeCropToGuide`), full SMAA T2x convergence, and embedded EXIF camera metadata.
- **Native Frostbite Settings Menu Integration**: Expands the in-game menus with live apply, two-way `RivalsUnleashed.ini` persistence, and `Reset to Default` honoring shipped defaults:
  - **PC Settings**: VSync, Limit FPS (including an automatic VRR cap), **Resolution Scale** slider (with native-resolution HUD overlays and fixed AR markers, health bars, and checkpoints), native **Anti-Aliasing** (`FXAA`, `SMAA`, `SMAA T2x`), **Graphics Presets** (including **Unleashed**), **Tonemapper** (`Default`, `AgX`, `GT7`), **Ambient Occlusion** (`HBAO Full`, `VBAO`), **Unleashed Lighting** and **Unleashed Reflections**, and unlocked **Texture**, **Mesh**, **Terrain**, and **Undergrowth** quality options.
  - **Audio Settings**: Restored **Master Volume** slider and **Speakers** mixing modes (`Stereo`, **`Headphones`**, `5.1 Surround`, `7.1 Surround`).
  - **Game Settings, Controls & Extras**: In-game controls for Rivals Unleashed's gameplay and input options, updated controller and keyboard binding screens, plus a little something to top it all off in Extras.
- **Faster Boot & Loading**: Makes startup boot logos and opening intro videos skippable by pressing any key (plus optional instant `SkipIntro` that leaves Career/story cutscenes untouched), unlocks a 20 ms CAS bundle decompression slice during loads (vs. vanilla's 3 ms), boosts texture/mesh streaming queues, removes artificial 300 ms fade holds, and yields synchronous poll loops.
- **Vanilla Stability & Bug Fixes**:
  - **Open-World Streaming, Save & Crash Fixes**: Initializes terrain virtual texture cascades and streaming Enlighten GPU atlases, caps terrain patch slots, guards `CasBundleCache`, `TextureStreamingManager`, `MeshStreamingManager`, `GenericEntityRenderer`, Havok TOI/velocity, Scaleform, `EAAudioCore`, and `bfx::RemoveResource` against overflows/crashes, adds atomic CRC32 save protection with `.backup` recovery, and upgrades Scaleform glyph caching for 4K UI.
  - **Event Launcher Fix**: Fixes Hot Pursuit and Interceptor events failing to start or immediately aborting.
  - **Hideout & Driving Camera Fixes**: Fixes vanilla camera sweeps or snapping to world origin while browsing settings, plus landing/bounce and camera shake bugs.
  - **Particle, Physics & Slow-Mo Fixes**: Keeps particle lifetimes, turbulence, and bounds accurate above 30 FPS, and fixes slow-motion suspension bounce, weapon impulse scaling, contact shove decay, and AI wheel spin.
  - **Settings UI Polish**: Smooth top-to-bottom entrance cascade animations (fixing vanilla Audio's hidden-row freeze and offscreen scrolled-row flash gradients) and cleaner option descriptions.
- **Audio Fixes and Improvements**:
  - **Engine, Spatial & AudioGraph Fixes**: Fixes engine and NOS synth audio above 30 FPS, along with 3D camera audio, tire and surface sounds, roadside/tunnel reflections, and traffic passbys. Also corrects high-FPS audio filter, LFO, and delay timing.
  - **Headphone Binaural Virtual Surround**: Replaces the game's broken `HrtfEncoder` with a custom binaural DSP engine (inspired by *Unbound*), routing stereo audio (Music, UI/HUD, Cinematics, VO) through cleanly without coloring.
  - **LFE Sub-Bass Fix**: Fixes vanilla's misrouting of subwoofer effects to the rear-left speaker (`ch5`) instead of the LFE channel (`ch7`), restoring proper subwoofer output in 5.1/7.1 Surround modes.
- **Display & Input**:
  - **Display & Presentation**: Native borderless and windowed modes (fixing Alt-Tab freezes, background 10 FPS frame limiting, and related crashes), Per-Monitor V2 High-DPI awareness for 1440p/4K displays, and DXGI Flip Model for smoother presentation and lower latency.
  - **Reflex & Anti-Lag 2**: Reduces input latency and provides smarter framerate capping with a driver-level limiter when `MaxFps` is set. Only exposed in PC Settings if the hardware supports it.
  - **Input & Controller Improvements**: Stops brief keyboard and mouse taps from getting dropped, fixes stale Alt-Tab input and controller stick snap glitches, mutes vibration and trigger rumble on keyboard or when unfocused, adds an adjustable `0%` to `30%` stick deadzone, and restores Xbox Impulse Triggers using rules from *Need for Speed Unbound*.
- **Discord Rich Presence**: Shows your live Redview County activity, faction, current car, and nearby player count on Discord, connecting and reconnecting automatically if Discord starts or restarts mid-game.
- **Native Single-Player Pause**: Freezes gameplay simulation, event/pursuit/cooldown timers, physics, AI, world audio, and controller rumble when opening the pause menu while in Single-Player (automatically disabled in AllDrive multiplayer and Hideouts).
- **Built-In Diagnostics**: Non-invasive 4-second frame-stall and crash stack unwinder (`HangWatchdog`) logging to `RivalsUnleashed.log`.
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

; Vertical Sync (true / false, default true):
;   true  = VSync On
;   false = VSync Off in menus and gameplay
VSync = true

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

Runtime logs are written to `RivalsUnleashed.log` next to `NFS14.exe` according to `LogLevel` (`Off`, `Error`, `Warn`, `Info`, or `Debug` under `[Diagnostics]`; default `Info`). Stall and crash stack traces (`HangWatchdog`) are always written on an unexpected stall or crash.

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
