# Rivals Unleashed Changes

| # | Topic |
| :--- | :--- |
| **1.** | **[Loader & Configuration](#1-loader--configuration)** |
| 1.1. | [Deployment & Bootstrap](#11-deployment--bootstrap) |
| 1.2. | [INI Configuration](#12-ini-configuration) |
| **2.** | **[Framerate Unlock & Frame Pacing](#2-framerate-unlock--frame-pacing)** |
| **3.** | **[Full-Scene Frame Interpolation](#3-full-scene-frame-interpolation)** |
| 3.1. | [Runtime Blueprint Patcher](#31-runtime-blueprint-patcher) |
| 3.2. | [Vehicles, Wheels, Lights, FX & Skidmarks](#32-vehicles-wheels-lights-fx--skidmarks) |
| 3.3. | [Cameras, Drivers & Active Aero](#33-cameras-drivers--active-aero) |
| 3.4. | [Helicopters, Projectiles & Weapons](#34-helicopters-projectiles--weapons) |
| 3.5. | [UI, HUD, Map & World Animations](#35-ui-hud-map--world-animations) |
| **4.** | **[Rendering & Graphics Upgrades](#4-rendering--graphics-upgrades)** |
| 4.1. | [Anti-Aliasing & Resolution Scaling](#41-anti-aliasing--resolution-scaling) |
| 4.2. | [Shadows, Lighting & Reflections](#42-shadows-lighting--reflections) |
| 4.3. | [Ambient Occlusion, Auto-Exposure & Tonemapping](#43-ambient-occlusion-auto-exposure--tonemapping) |
| 4.4. | [Depth of Field, Motion Blur & Depth Optimizations](#44-depth-of-field-motion-blur--depth-optimizations) |
| 4.5. | [DirectX 11 RHI & Shader Optimizations](#45-directx-11-rhi--shader-optimizations) |
| **5.** | **[Display, Swapchain & Low Latency](#5-display-swapchain--low-latency)** |
| 5.1. | [High-DPI, Viewport Scaling & Swapchain](#51-high-dpi-viewport-scaling--swapchain) |
| 5.2. | [Window Modes & Alt-Tab Stability](#52-window-modes--alt-tab-stability) |
| 5.3. | [AMD Anti-Lag 2 & NVIDIA Reflex](#53-amd-anti-lag-2--nvidia-reflex) |
| **6.** | **[Input & Controllers](#6-input--controllers)** |
| **7.** | **[Audio](#7-audio)** |
| 7.1. | [Engine, Spatial & High-FPS Audio Fixes](#71-engine-spatial--high-fps-audio-fixes) |
| 7.2. | [Headphone Binaural Surround & LFE Routing](#72-headphone-binaural-surround--lfe-routing) |
| 7.3. | [EAAudioCore Crash & Codec Fixes](#73-eaaudiocore-crash--codec-fixes) |
| **8.** | **[Photo Mode & Quick Snapshot](#8-photo-mode--quick-snapshot)** |
| 8.1. | [Triggers, Controls & Session Safety](#81-triggers-controls--session-safety) |
| 8.2. | [Camera Rig & World Collision](#82-camera-rig--world-collision) |
| 8.3. | [Effects Drawer, LUTs & World Staging](#83-effects-drawer-luts--world-staging) |
| 8.4. | [Native UI & Lossless PNG Capture](#84-native-ui--lossless-png-capture) |
| **9.** | **[Settings Menus & Native UI](#9-settings-menus--native-ui)** |
| **10.** | **[Gameplay, Pause, Loading & Saves](#10-gameplay-pause-loading--saves)** |
| 10.1. | [Native Single-Player Pause](#101-native-single-player-pause) |
| 10.2. | [Intro Skip & Video Playback](#102-intro-skip--video-playback) |
| 10.3. | [Faster Loading & Asset Streaming](#103-faster-loading--asset-streaming) |
| 10.4. | [Save Hardening & Recovery](#104-save-hardening--recovery) |
| 10.5. | [EMP Targeting & Event Spawner Fixes](#105-emp-targeting--event-spawner-fixes) |
| **11.** | **[Online, Networking & Discord Rich Presence](#11-online-networking--discord-rich-presence)** |
| **12.** | **[Vanilla Bugfixes & Engine Stability](#12-vanilla-bugfixes--engine-stability)** |
| 12.1. | [Physics, Slow-Mo & Havok Fixes](#121-physics-slow-mo--havok-fixes) |
| 12.2. | [Camera, Wheel, Loose-Part & Particle Fixes](#122-camera-wheel-loose-part--particle-fixes) |
| 12.3. | [Streaming, Terrain, Renderer & Scaleform Fixes](#123-streaming-terrain-renderer--scaleform-fixes) |
| **13.** | **[Diagnostics & Logging](#13-diagnostics--logging)** |

## 1. Loader & Configuration
Handles safe runtime injection, executable validation, DRM unpack detection, and INI persistence.

### 1.1. Deployment & Bootstrap
- Ships a minimal `dinput8.dll` proxy and ASI loader (`AsiLoader`) paired with `Scripts/RivalsUnleashed.asi` (or drop `Scripts/` into an existing ASI loader)
  - loads `.asi` plugins from `Scripts/` and the game root while forwarding all 6 standard `dinput8.dll` exports to System32 so stock DirectInput behavior stays intact
  - returns `S_FALSE` from `DllCanUnloadNow` when active so COM cannot unload the proxy early
  - compiles Release binaries with `/GL`, `/LTCG`, `/Gy`, `/Gw`, and `/OPT:REF,ICF` for whole-program optimization, COMDAT folding, and dead-code stripping
  - enforces layered CMake static-library boundaries (`ru_core_base` through `ru_photomode`) with build-time `#include` verification (`ru_check_layers`), a unified `RenderPipeline` stage hub, and hardened fixed-capacity callback registries (`Callbacks`) with overflow logging
- Restricts activation to `NFS14.exe` x64 v1.4.0.0 so helper executables like `ActivationUI.exe` are left untouched
- Guards process attach with a per-process mutex so having both `dinput8.dll` and `RivalsUnleashed.asi` present never double-hooks the game
- Pins the module in memory on attach so external `FreeLibrary` calls cannot unmap active hooks or threads
- Defers hook installation past `Activation64.dll` decryption without holding Loader Lock so startup never deadlocks
  - detects unpack completion across 6 encrypted code and typeinfo probes via early IAT hooks, `DirectInput8Create`, and a fallback watchdog
  - restores early IAT hooks and initializes all 67 subsystems in dependency order once decrypted
- Verifies `.pdata` function bounds and expected instruction bytes before every patch to prevent patching mismatched binaries
  - wraps multi-site inline, mid, byte, and vtable (`AddVtablePatch`) installs in `HookTransaction` so partial verification failures roll back cleanly
  - uses cache-line-aligned striped call counters and atomic empty `SideTable` fast paths to prevent cross-core lock contention on parallel worker hooks
  - flushes boot diagnostics and runs ordered shutdown cleanup while keeping the module pinned in memory

### 1.2. INI Configuration
- Loads and saves `RivalsUnleashed.ini` next to `RivalsUnleashed.asi` (falling back to the game folder) for persistent human-editable configuration
  - preserves UTF-8 BOM, line endings, indentation, and inline comments when saving from in-game menus
  - strips deprecated legacy keys automatically when saving from in-game menus
  - writes changes atomically via a temporary file so interrupted saves cannot corrupt the INI
  - logs warnings and falls back to defaults on invalid values so typos never break startup

## 2. Framerate Unlock & Frame Pacing
Unlocks the render framerate while keeping simulation locked at 30 Hz and preventing settings flushes from reverting changes.
- Intercepts command-line arguments in `fb::ExecutionContext::ctor` to inject framerate, interpolation, display, terrain, and audio flags before boot
  - strips `-GameTime.MaxSimFps` and `-GameTime.ForceSimRate` so external flags cannot break 30 Hz physics
  - deduplicates managed flags while preserving unrelated arguments like Frosty `-dataPath` or `-Render.ForceFov`
- Unlocks render framerate via `GameTimeSettings.MaxVariableFps` while clamping `MaxSimFps` to 30 Hz so physics, AI, timers, and multiplayer stay authentic
  - queries exact rational display refresh rates via `QueryDisplayConfig` so automatic capping matches the active monitor
  - raises Frostbite's cap to `10000` when uncapped or when Anti-Lag 2 / Reflex caps frames so limiters never fight each other
- Bypasses `GameTime::tick` Mode 4's trailing 8-sample sim-frame average clamp so occasional slow 30 Hz ticks cannot drag down render pacing
- Disables `GameTimeSettings.DoubleNoTickWait` to eliminate redundant sleeps on non-sim frames
- Extends `fb::isWindowVisible` to require foreground focus so Borderless and Windowed modes engage Frostbite's 10 FPS background throttle on Alt-Tab
- Re-syncs 11 Frostbite settings containers via live reflection on Lua, settings, console flushes, and periodic Present checks so the engine cannot revert mod settings
  - caches validated `SettingsManager` container pointers across 500 ms ticks and throttles unchanged `GstInput` deadzone sync to 5 s to cut periodic overhead
- Unlocks `JobManager`'s processor cap from 6 up to 16 logical cores (`JobSystemOpt`) to scale CPU workloads across modern multi-core CPUs
  - raises general job worker priority from `BELOW_NORMAL` to `NORMAL` and elevates Render (`Job1`) and SP Server (`Job5`) to `ABOVE_NORMAL` to eliminate 2-level priority inversion
  - clears sequential logical-core ideal hints on 8+ thread CPUs so Windows spreads workers across physical cores instead of clustering on SMT siblings
  - skips redundant `ResetEvent` kernel calls on auto-reset worker events in `LocalJobThread::workerLoop`
  - replaces broadcast waiter wakeups in `PriorityJobQueue::wakeWaiters` with affinity-aware selective waking (`PriorityJobQueue::push` + `wakeWaiters`) so single-job pushes stop waking every sleeping worker

## 3. Full-Scene Frame Interpolation
Interpolates vehicles, cameras, wheels, FX, drivers, aero, helicopters, projectiles, weapons, HUD, and world animations from 30 Hz simulation to native render FPS.

### 3.1. Runtime Blueprint Patcher
- Rewires `DataBusData::PropertyConnections` at runtime via `BlueprintPatcher` so Frosty mods and custom bundles are not required
  - excludes level and world schematics (`levels/*`, `SubWorldData`, `WorldPartData`) so server and spawn logic stay untouched
  - routes `RaceVehicleComponentProxyData` transforms to `InterpolatedTransform` for HUD, audio, collectibles, and traffic pass-bys to remove 30 Hz jitter
  - routes `RaceVehicleComponentProxyData` `RPM` to `InterpolatedRpm` in `ui/hud/*` so tachometers sweep smoothly without altering vehicle audio
  - routes `VehicleWeaponEntityData` transforms to `InterpolatedTransform` for weapon visuals and audio while keeping targeting on 30 Hz
  - moves `ui/easeoutanimation` client `StopWatchEntityData` from `PreSim` to `PostFrame` so Hideout and Command Post menus scroll at render FPS
  - replaces per-blueprint heap allocations and `Sleep(0)` spin waits with stack buffers, condition variables, and bounded caches to avoid streaming stalls

### 3.2. Vehicles, Wheels, Lights, FX & Skidmarks
- Expands `ClientRaceVehicleComponent` (`0x13D0` to `0x1530`) to interpolate both local player and replicated AI, cop, traffic, and MP vehicles smoothly
  - snaps history on > 20 m teleports, respawns, wrecks, and car swaps to prevent streaking
  - seeds 0-tick spawn frames directly from `IRaceVehicle` so newly spawned cars never flash at world origin
  - detects resting states and backward `t` wraps so parked and sleeping Havok cars never jitter or oscillate
  - publishes interpolated body transforms only on replicated vehicles so traffic flares lock to chassis without causing local Hood camera cabin clipping
  - refreshes `Component::ownerTransformChanged` on replicated sim ticks to eliminate 30 Hz lurching
  - guards null `m_vehiclePhysics` to prevent crashes on culled or despawning vehicles
- Interpolates wheel spin, contact patches, lights, vehicle FX, and tire skidmarks to eliminate 30 Hz visual desync on cars
  - interpolates `WheelNFS` spin from unwrapped double-precision scalar angles to stop backward wheel-spin reversal above 115 km/h
  - interpolates wheel contact-patch positions so tire emitters stay anchored to the road
  - opts `ClientRaceLightComponent` into frame interpolation so headlights, brake lights, blinkers, and sirens stay locked to the chassis
  - updates `ClientFxComponent` and `ClientFxComponentProxy` at render FPS with proper `tooFar` propagation so exhaust, NOS, and turbo FX stay smooth
  - guards steady-state FX proxy refreshes so render frames never double-step states, spam weather queries, or drop one-shot backfires
  - feeds interpolated wheel-surface contact normals and positions into vehicle FX emitters for smooth road spray and smoke
  - interpolates `ContactTrailManagerEntity` skidmarks with a live `PostFrame` head so skidmarks stop projecting ahead of moving tires

### 3.3. Cameras, Drivers & Active Aero
- Adds per-instance `SideTable`-backed `CinebotCamera` interpolation so camera motion, FoV, focus point, and target distance stay smooth
  - detects explicit cuts, > 20 m jumps, and 0-tick `BlendTime == 0` cuts so scene transitions never smear
  - snaps > 120-degree Look Back turns with `safeTarget` velocity lockstep to stop backward camera sliding at high speed
  - defers `PostSim` native camera writes to eliminate 30 Hz HUD and angular-velocity sawtooth
  - freezes interpolation while paused to stop camera jumps on pause entry
  - steps immediately when activated after `PostSim` so cameras never render at `(0, 0, 0)`
  - ignores `isDebugUpdate` background cameras during Timeline cutscenes so inactive cameras never hijack telemetry
- Interpolates animated drivers and 8-channel active aero so interior poses and spoilers move at render FPS
  - refreshes `ClientAnimatedDriverComponent` poses at render FPS while preserving 30 Hz shift-animation fields so gearshifts never get wiped
  - reorders `ClientAnimatedDriverGameStateInterfaceComponent` to `PreAnimation`/`PostAnimation` so poses align with interpolated cars
  - defers driver spawning from `postFrameUpdate` to `postPhysicsSync` for clean spawn timing
  - interpolates all 8 `ClientAnimationComponent` wing and airbrake channels via `SideTable` for smooth spoiler motion
  - fixes broken vanilla wing math on `highSpeedWingMovementSimple` and combined aero channels so all aero states animate properly

### 3.4. Helicopters, Projectiles & Weapons
- Interpolates helicopters, vehicle weapon projectiles, spotlights, rotor wash, and weapon outputs at render FPS
  - applies physics-isolated visual transforms on `ClientVehicleWeaponProjectileEntity` so Havok collisions stay untouched
  - restores authoritative sim transforms before physics and `ClientAttackHeliEntity::update` to preserve exact flight and hit detection
  - runs eager post-physics interpolation on projectiles to eliminate 30 Hz forward-back sawtooth
  - interpolates nose-gimbal spotlights relative to the mount offset (for player and AI/remote helicopters) and interpolates ground rotor wash
  - publishes `InterpolatedTransform` on `ClientVehicleWeaponEntity` so Pursuit Tech UI stays smooth across deinit/reinit cycles

### 3.5. UI, HUD, Map & World Animations
- Interpolates screen FX, reticles, HUD gauges, map controls, and procedural world animations to match high framerates
  - moves `ClientUIScreenEffectEntity` into a `SideTable` to fix a 16-byte arena overflow
  - evaluates live interpolated camera transforms inside `ClientUIScreenEffectEntity` to eliminate 1-frame-stale HUD velocity snaps
  - wraps heading deltas into `[-pi, +pi]` and smooths `m_cameraAngularVelocityZ` over 1/30 s to stop windshield rain spikes and jitter
  - adds opt-in `SideTable` and dual-pass interpolation support for `TransformMultiplierEntity`
  - interpolates EMP lock-on reticles, distance scale, and lock/lose bars in Phase 1 `PostFrame` so targeting HUD tracks moving targets smoothly
  - redirects `ClientUIVehicleDisplayEntity` to `m_interpolatedTransform` so Speed Camera and world car tags stop juddering
  - smooths 30 Hz HUD bars and meters (`BarEntity`, `MeterEntity`, `RotatableBarEntity`, `TexturedBarEntity`) without adding lag to render-rate gauges
  - scales procedural world and foliage wind phase increments by `dt * 30` so foliage sways at authentic speed
  - makes `SubMenuMapWidget` cursor friction, acceleration, position, map zoom, and pan-follow framerate-independent to stop quadratic speed surges
  - scales the AllDrive rotating map ring by `dt * 30` with angle wrapping so it spins at authentic speed
  - routes `ticks == 0` render frames into `Client::updateInput` when menus are active so Hideout and Command Post navigation runs at render FPS
  - normalizes `UIInputManager::updateActions` hold-repeat cadence above 30 FPS against the 30 FPS period so menu and EasyDrive scrolling stops speeding up at high FPS

## 4. Rendering & Graphics Upgrades
Upgrades anti-aliasing, resolution scaling, shadows, reflections, ambient occlusion, auto-exposure, tonemapping, depth of field, motion blur, and DirectX 11 RHI performance.

### 4.1. Anti-Aliasing & Resolution Scaling
- Restores hidden `SMAA` (1x) and `SMAA T2x` options, adds `FSR 3.x` / `FSR 4.x` temporal upscaling, and exposes power-user `FXAA Low` and `FXAA Medium` tiers
- Replaces SMAA Pass 1 (`SMAAEdgeDetection`) for both SMAA 1x and T2x to lower GPU edge-detection cost
  - reads packed luma from `srcColor.a` via `GatherAlpha` instead of recomputing luminance per tap
  - gates depth reads to `[0.12, 0.20)` luma contrast so over 95% of pixels skip sampling the depth buffer
- Centralizes subpixel viewport jitter in `JitterController` (`WorldRenderer::setupViews`) using the incoming update `frameCounter` for SMAA T2x and upscaling
- Generates per-pixel `R16G16_FLOAT` screen-space motion vectors and an `R8_UNORM` reactive mask (`MotionVectors`, split into modular shaders, GPU, capture, and stage units) for camera motion, rigid/composite/skinned meshes, procedural foliage/cloth, and transparents, feeding `SMAA T2x`, `FSR 3/4`, and post-AA `MotionBlur`
  - builds the reactive mask in a compute shader (`CS_ReactiveMask`) and shares a zero-copy motion-vector handle with the FSR 3/4 bridge (with Stage 24 reactive prep fused into `CS_FsrPrep`)
- Rewrites SMAA T2x Pass 4 (`SMAATemporalReprojection`) to fix temporal ghosting, blur, and foliage strobing
  - consumes `MotionVectors` velocity (`main_mv_stdz`/`main_mv_revz`) with 3x3 closest-depth dilation and reactive-mask blend damping, falling back to CPU FP64 camera-relative depth reprojection (`moving_stdz`, `moving_revz`, `static`, `cut`) when unavailable
  - flushes dirty projection matrices when Motion Blur is Off so camera-relative T2x reprojection never breaks without motion blur
  - uses a 2-frame FIR (`0.50`), 5-tap color-hull clamping, fractional-offset Laplacian unsharp compensation, and dual-gated rejection tapering to keep edges sharp without 1-pixel foliage shimmer
- Adds AMD FidelityFX Super Resolution (`FSR 3.x` and `FSR 4.x`) temporal upscaling over a DX11-to-DX12 interop bridge (`FsrDx12Bridge`, `TemporalAa`, `Upscaler`)
  - bridges D3D11 render targets and `MotionVectors` buffers to D3D12 via shared textures and `ID3D11Fence`/`ID3D12Fence` synchronization, loading `amd_fidelityfx_loader_dx12.dll` / `amd_fidelityfx_upscaler_dx12.dll` (and driver `amdxcffx64.dll` for FSR 4 when present)
  - auto-detects live provider versions (`FSR 3.1.x` / `FSR 4.x`) for UI labels, supports 5 quality presets (`NativeAA`, `Quality`, `Balanced`, `Performance`, `UltraPerformance`), configurable sharpening (`UpscalerSharpness`), Halton(2,3) phase-matched jitter, automatic negative texture `MipmapBias`, and graceful fallback when unavailable
- Applies FSR 1 EASU spatial upscaling with configurable RCAS sharpening (`Upscaler`) when `SMAA T2x` runs below `100%` `ResolutionScale`, while keeping scaled windowed-sinc resampling for other manual modes and >100% SSAA downsampling
- Replaces Frostbite's Lanczos resampler with a 1-pass bilinear-paired scaled windowed-sinc resampler for sharper upscaling and cleaner SSAA downscaling
- Fixes AR overlays and 3D HUD widgets under `ResolutionScale != 100%` and SMAA T2x so overlays align and occlude properly
  - syncs `RacingFeatures` overlay viewports to unscaled display dimensions so jump arcs, junction signs, and start regions align at any scale
  - clears and restores SMAA T2x jitter around AR draws to stop overlay jitter and suppresses AR overlays in Photo Mode
  - runs an on-demand de-jittered `SV_Depth` resample pass so road AR overlays and 3D HUD widgets depth-test accurately at non-100% scale
  - guards two `1/sqrt(0)` NaN normalizations in `ClientUIScreenRenderEntity::update` so vertical camera angles never break 3D UI billboards
- Allocates `m_uiFullResOverlayRts` at native display resolution so Scaleform HUD stays sharp at any `ResolutionScale`
- Normalizes `Chromostereopsis` chromatic aberration offsets to a 1920px baseline so strength stays consistent at 4K and 200% SSAA captures
- Fixes occlusion queries under resolution scaling and high FPS so lens flares and sky visibility stay accurate
  - scales expected viewports for lens flares and `OcclusionQueryManager` to internal render resolution
  - scales `OcclusionQueryManager`'s 100-frame idle retirement timer by render FPS (`100..2000` frames) to stop excessive query churn
- Fixes `DxShaderContext::bindSamplersAndStaticTextures` under non-zero `MipLODBias` so resolution scaling preserves 16x AF and global `MipmapBias`

### 4.2. Shadows, Lighting & Reflections
- Adds the `Unleashed` Lighting Quality tier for sharper, longer-range shadows with physically based penumbras
  - raises sun CSM to `3072` 24-bit (`350 m` reach, `0.32x` first slice) and spot shadows to `1024` 24-bit for cleaner shadow detail
  - replaces Cascade 0 with a 5-pass hybrid compute + reconstruction `0.533 deg` sun-disc PCSS pipeline for smooth contact-hardening shadows
  - adds a half-res depth prepass, tiered blocker search, quarter-res tile classification, 3x3 dilation, bilateral denoising with foliage stipple fixes, and 5-tap quincunx contact shadows to keep Cascade 0 fast and clean
  - uses cross-gated 3x3 blocker + 4x4 tent PCF on Cascade 1, unrotated 4-tap RGSS PCF on Cascade 2, and 1-tap bilinear PCF on Cascade 3 for balanced quality
  - lazily compiles and allocates `Unleashed` PCSS shaders only when enabled so `Default` lighting avoids unused shader overhead
- Replaces stock `Default` Quality=1 shadow filtering with an unrolled bit-exact 5x5 tent shader (`PS_StockTentFast`) to eliminate vanilla's 25-iteration loop
- Fixes vanilla Low preset staying stuck on `Pcf4x4` shadow quality because `Graphics.lua` sends enum strings to a `Uint32` field
- Adds FPS-aware temporal caching (`ShadowCascadeCache`) for far cascades C2 and C3 to save CPU culling and GPU draw time
  - caches C2 (every 1/2/3 frames) and C3 (every 2/4/6 frames) with cadence staggering so refreshes never spike together
  - freezes cached slice matrices and frustums for clean seams and renders refreshed slices zero-copy directly into cached targets
  - invalidates immediately on Photo Mode, sun rotation, camera displacement, or settings changes to prevent stale shadows
- Replaces `DeferredPointLightCS` with an optimized tiled-lighting compute shader and removes Frostbite's Intel GPU blacklist (`TiledLightsFix`) to speed up point lighting and enable Intel Arc support
  - adds true 6-plane tile frustum culling, per-tile non-sky `[minD, maxD]` with a 32-bit 2.5D Z-bitmask, empty-tile early-out, and per-light attenuation/NdotL guards to eliminate light pop-out and silhouette overdraw
  - fixes `+0.5` pixel-center reconstruction and YCbCr car-paint F0 decoding, removes the 512-light input cap, and guards against MSAA targets
- Adds the `Unleashed` Reflection Quality tier raising dynamic car cubemaps to `1024x1024` with 512px envmap shadows for crisper car reflections
- Restores `DynamicEnvmapShadowResolution = 512` on High and Ultra presets to undo `Graphics.lua` downgrading it to `256`
- Amortizes dynamic reflection cubemaps to 3 faces per frame (`DynamicEnvmapOpt`) to cut cubemap CPU and GPU cost in half
  - alternates `{+X, -X, +Y}` and `{+Z, -Z, -Y}` triplets while flushing all 6 faces on Photo Mode, cold start, resolution change, or > 20 m teleport
  - reads the live depth cubemap directly via cached SRVs (removing the redundant depth copy and saving 24 MiB of VRAM) and defers color-only copies to `rawColorCube` until movement requires reprojection (zero copies while stationary)
  - reprojects stale faces using an optimized 1-pixel/thread 3-step depth-guided parallax shader with CPU-precomputed camera deltas, sky fast paths, and disocclusion guarding
  - replaces `GenerateMips` with a dirty-face bilinear-tap SPD compute downsampler (3 faces while stationary, 6 while moving) writing directly into the UAV-enabled color cubemap
  - forces the dynamic envmap depth cubemap to 1 mip with a matching DSV array-slice decoder to reclaim 2-8 MiB of unused VRAM
  - skips `DynamicEnvmapShadow` CPU builds and GPU draws when the camera is stationary (`< 0.15 m`) and the sun has not moved
- Scales planar road reflection resolution dynamically to half resolution on dry inland roads (`PlanarReflectionOpt`) to cut GPU cost without degrading wet roads or water
  - keeps full `0.4x` planar resolution when weather is wet, on coastal water or mirror surfaces, on bridges/overpasses (> 4 m), in Hideout/Garage, or in Photo Mode

### 4.3. Ambient Occlusion, Auto-Exposure & Tonemapping
- Unlocks hidden full-resolution `HBAO Full` (`HbaoHalfResEnable = 0`) for sharper vanilla ambient occlusion
  - scales `HbaoTemporalFilterMaxNumFrames` (`8..64`) with render FPS so stock `HBAO` and `HBAO Full` preserve their 267 ms temporal window at 60-240 FPS
- Adds full-resolution analytical Ground-Truth AO (`GTAO`, XeGTAO) in `HbaoSystem::drawHbao` for cleaner contact occlusion than `HBAO Full` at lower GPU cost
  - builds a 4-mip half-res `R32F` depth pyramid (1/2 to 1/16) in one compute dispatch with `GatherRed`
  - runs full-res 3x4 temporal / 4x4 static XeGTAO horizon integration with foreground-only thin-occluder compensation, mip-3 pure-sky tile early-out, zero-LDS 8x4 Wave32 swizzle, and analytic geometric normals
  - denoises in a single full-res LDS bilateral pass (fused temporal under TAA/FSR with 5:6:5 guide normal packing and branchless 3x3 variance clamp) and composites with Jimenez multi-bounce colored AO (dropping `tDepthFull` and early-discarding unoccluded pixels)
  - lazily defers stock `HbaoSystem` render-target allocation while GTAO is active to reclaim 47 MiB at 1080p and 190 MiB at 4K (allocating on demand if switched back)
- Replaces Frostbite's sparse pixel-skipping auto-exposure with a 2-pass 100%-coverage FP32 compute reduction to eliminate flickering exposure jumps
  - filters non-finite NaN/Inf pixels and fixes cold-start dark snaps and `WAS_STILL_DRAWING` corruption via a generation-tagged 4-slot staging ring
  - makes exposure adaptation framerate-independent (`1 - exp(-dt / adjustTime)`) so light-to-dark transitions match 30 FPS speed
  - resets exposure cleanly on camera cuts, prevents `ForceExposure` ring pollution, and removes the `autoExposureArea` `0.999 -> 1.0` discontinuity
  - fixes `Dx11RenderDevice::tryMap` returning `true` with a null `pData` pointer on device-lost or OOM errors to prevent crashes
- Adds `AgX` and `GT7` HDR tonemappers alongside vanilla `Default` without extra pass overhead
  - compute-bakes `AgX` or `GT7` fused with Frostbite's 32^3 Color Grading LUT into a cached 64^3 3D LUT (`R10G10B10A2_UNORM` with `RGBA8` fallback)
  - uses a zero-branch fast path for steady gameplay and a full uber path when distortion, chromatic aberration, or ironsights DoF is active

### 4.4. Depth of Field, Motion Blur & Depth Optimizations
- Replaces stock SpriteDof globally with a 7-blade Cinema Prime near+far bokeh pipeline (`DiaphragmDof`) for realistic aperture bokeh without foreground edge bleed
  - scales ring count (1 to 6 rings, 8 to 148 taps) by blur radius and bypasses DoF below `0.45 px` CoC to keep gameplay fast
  - builds the 5-mip pyramid through separate scratch targets to eliminate AMD RDNA 2 DCC simultaneous RTV/SRV TDR crashes
  - applies tent cleanup to the near field only so far 7-blade rims stay crisp while preserving vanilla ESF/EMP vignette and additive blur
  - adds a zero-stall 1x1 `RGBA32F` GPU focus meter for center-crosshair depth, subject-bounded autofocus, and automatic near-field skipping
  - adapts optics smoothly across Gameplay (`f/11` car-center focus, 10 m Hood/Bumper look-ahead), Hideout (`f/2.8` Cinebot AF), Event/Takedown sweeps (`f/4.0` targeted vehicle OBB tracking), Crash (`f/4.0`), and Photo Mode (`f/1.4..f/22`)
- Fixes Frostbite's global SpriteDof fallback constructor bug (`SpriteDofMinRadiusLayer1`/`2` patched from `33/33` to `14/28`) so layer 1 is no longer dead
- Tears down stock scene motion blur targets and passes (`EnginePatches`) while preserving wheel radial motion blur
  - skips the `MotionBlurEnable` `HDR 1` allocation, velocity target allocation (`view+0x1B8/+0x1C0/+0x1C8`), and `worldVelocity`/`worldMotionBlurMask` draw passes while routing `worldMainTransparent` and `worldFgTransparent` consistently to `HDR 0`
  - decouples `PostProcess::drawRadialMotionBlur` onto `HDR 0` before transparents so spinning wheel blur keeps working without full-screen motion blur overhead
- Replaces stock scene motion blur with a post-AA tile-classified motion blur pipeline (`MotionBlur`) driven by `MotionVectors`
  - classifies 16x16 tiles into 9 buckets (Tier 0 copy, Tier 1 uniform 2/4/6/8-pair, and Tier 2 boundary 2/4/6/8-pair passes) with depth-aware foreground/background weights, radial blur support, and 30 FPS reference shutter scaling
- Enables `WorldRenderSettings.ReadOnlyDepthEnable = 1` and marks `DecalVolumeRenderer`'s `RenderTargetSet` read-only to eliminate the redundant full-res depth copy

### 4.5. DirectX 11 RHI & Shader Optimizations
- Precompiles mod HLSL shaders on up to 6 normal-priority background workers (scaled by CPU core count with `busyWorkers`-aware spawning) into a hashed in-memory DXBC bytecode cache so first-frame render passes avoid synchronous `D3DCompile` stutters
  - persists compiled DXBC bytecode to `RivalsUnleashed.shadercache` next to the module (with temp fallback), keyed by dual-64-bit source hashes, entry/target/macros, and `d3dcompiler_*.dll` version stamps with FNV-1a integrity verification so repeat launches skip `D3DCompile`
- Passes `D3D11_ASYNC_GETDATA_DONOTFLUSH` in `Dx11RenderDevice::beginFrameAndWaitGpuFence`'s spin loop to stop redundant per-iteration GPU command-buffer flushes
- Restores DX11.1 constant buffer offsetting and `WRITE_NO_OVERWRITE` instancing (`Dx11RhiOpt`) to reduce CPU draw-submission overhead
  - fixes both `DxConstantBufferPool::releaseMapping` mutex leaks and initializes uninitialized `m_frameIndex` in `DxConstantBufferPool::ctor`
  - releases DX11 thread ownership across `WorldRenderer::buildDrawPasses` cull-job waits so async `shaderProcessJob` workers run concurrently without worker-exhaustion deadlocks
- Skips dead debug `StringBuilder` formatting in `Dx11RenderContext::clear` to eliminate wasted per-clear CPU string work
- Eliminates `+1` COM refcount leaks across all 4 `DxStateCache::get*State` caches and `Dx11RenderContext::setSamplerState` so D3D11 state objects stop leaking permanently
- Replaces `DxAsyncResourceManager::waitForRequest`'s `Thread::sleep(1)` spin and request-ID comparison with per-request `m_done` condition-variable waiting (eliminating out-of-order ID and wraparound races) and drains all remaining queued requests in `~DxAsyncResourceManager`
- Replaces full `ShaderSystem::updateSurfaceSolutions` rebuilds with incremental dirty-hash updates and adds mutex-safe `pruneUnusedDatabases` locking (`ShaderSystemFix`) to eliminate streaming shader-rebuild hitches

## 5. Display, Swapchain & Low Latency
Fixes High-DPI scaling, upgrades DXGI presentation, stabilizes Alt-Tab across all window modes, and integrates AMD Anti-Lag 2 and NVIDIA Reflex.

### 5.1. High-DPI, Viewport Scaling & Swapchain
- Enables Per-Monitor DPI Awareness V2 early in `DllMain` so 1440p and 4K displays render at native resolution under Windows scaling
- Fixes `UICppScreen::setupViewport` dividing `W / H` instead of `W / layoutW` so 4K UI stops shrinking and 16:10 UI stops clipping horizontally
- Upgrades Scaleform's 4K glyph cache (`2048x2048`, 3 textures, 184px slots, 1024 vector cache, `1.25f` raster scale) so 4K fonts render cleanly without thrashing
- Upgrades DXGI swapchain presentation for lower latency, VRR support, and Alt-Tab stability
  - isolates the primary swapchain so probe or secondary swapchains pass through untouched
  - upgrades windowed single-sample swapchains to `DXGI_SWAP_EFFECT_FLIP_DISCARD` with `ALLOW_TEARING` for lower latency and Independent Flip
  - preserves added flags across `ResizeBuffers` to prevent Frostbite fatal errors and retries `Present` without tearing on `INVALID_CALL`
  - rebuilds `ResizeBuffers` and RTVs after `SetFullscreenState(TRUE)` to eliminate permanent Alt-Tab Flip Model freezes
  - aligns `IDXGIDevice1::SetMaximumFrameLatency(2)` with `RenderAheadLimit = 2` to cut queued frame latency
  - enforces `VSync` consistently across menus and gameplay and logs `GetDeviceRemovedReason()` on device loss

### 5.2. Window Modes & Alt-Tab Stability
- Adds live 3-way `Windowed`, `Borderless`, and `Fullscreen` window management to prevent Alt-Tab freezes, taskbar lockouts, and viewport desync
  - enforces `WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX` and `WS_EX_APPWINDOW` on Borderless windows so Alt-Tab and taskbar restore work cleanly while preserving DirectFlip
  - periodically re-strips restored borders and blocks vanilla `MoveWindow(0, 0)` so Borderless stays aligned
  - centers Windowed mode with DPI-aware `AdjustWindowRectExForDpi` borders
  - applies `WS_SYSMENU`, `WS_MINIMIZEBOX`, and `WS_EX_APPWINDOW` on the window owner thread after fullscreen `CreateSwapChain`, `SetFullscreenState(TRUE)`, and before minimize so Alt-Tab and taskbar restore work reliably without racing DXGI transitions
  - dispatches cross-thread window positioning via a threadpool worker to avoid load-time `WM_SIZE` deadlocks
  - honestly rejects `SetFullscreenState(TRUE)` in Borderless/Windowed to prevent shrunken 75% UI and overlay deadlocks
  - self-heals `Dx11Screen` backbuffer/UI safe-rect drift, recovers initial boot foreground focus within 3.5 s, and preserves ANSI/Unicode `WndProc` semantics

### 5.3. AMD Anti-Lag 2 & NVIDIA Reflex
- Integrates zero-SDK AMD Radeon Anti-Lag 2 (DX11) to lower input latency and provide driver-level frame capping on supported AMD GPUs
  - serializes Anti-Lag 2 mode and `maxFPS` state transitions onto `Dx11Render` outside `Present` (with immediate-context flush before disengage and 250 ms focus-return debounce) so driver globals are never mutated concurrently
  - drains in-flight waits during swapchain transitions, disengages (`eMode = 2`) on focus loss, occlusion, or device loss to prevent Alt-Tab TDRs, and falls back to Frostbite's limiter on fault
- Integrates zero-dependency NVIDIA Reflex (DX11) (`Off`, `On`, `On + Boost`) to lower input latency and provide driver-level frame capping on supported NVIDIA GPUs
  - wires all 7 Reflex latency markers across simulation, input, render-submit, and present via a cross-thread FrameID FIFO
  - registers the official `PCLStatsTraceLoggingProvider` ETW provider and ping thread so NVIDIA Overlay, FrameView, and PresentMon report live PC Latency

## 6. Input & Controllers
Fixes dropped fast taps, zero-`dt` gamepad glitches, deadzone rigidity, background rumble, and adds Xbox Impulse Triggers.
- Fixes `Win32RawKeyboard::wndProc` and `Win32RawMouse::wndProc` wiping the `wentDown` bit on same-frame release so sub-33 ms fast taps are never dropped
  - promotes `wentDown | wentUp` frames in `Win32RawKeyboard::update` and clears cached keyboard/mouse state on focus loss to prevent stuck inputs
- Guards `XInputPad::read` against `dt < 1e-4` or non-finite values so `1 / dt` NaNs never slam sticks to `-32768`
- Gates disconnected `XInputGetCapabilities` polling on `WM_DEVICECHANGE` notifications with a 2 s backoff (and skips redundant checks on connected pads) to eliminate per-frame XInput polling stalls
- Makes controller thumbstick deadzone adjustable (`0%..30%`), updating `ClientSettings` center and axial deadzones plus existing `GstInput` profile overrides
- Adds 4-motor Xbox One / Series Impulse Triggers via dynamic WinRT `Windows.Gaming.Input` using *Need for Speed Unbound*'s trigger rules
  - drives LT brake lockup and RT wheelspin from 4-wheel ground-contact-gated longitudinal slip past a 20% trigger pull gate
  - reads `RaceVehicleTransmissionController` FSM state to deliver a 50 ms RT gearshift kick
  - handles controller hotplug events, virtual XInput slot-shift mapping, deduplicated updates, and seamless XInput fallback
  - offloads WinRT `Windows.Gaming.Input` initialization, vibration, and enumeration to a dedicated MTA worker thread with 16 ms coalescing so startup and gameplay never block on Bluetooth/HID stalls
  - caches `GstInput` deadzone reads for 500 ms with a zero-stick early-out to reduce per-frame overhead
- Clamps `XInputPad` rumble motor intensities to `[0, 1]` before `uint16` conversion so out-of-range values never wrap around
- Mutes WGI and XInput controller rumble during SP pause, while driving on keyboard (configurable via `MuteControllerRumbleOnKeyboard`), and on focus loss (fixing vanilla's dead constant-1 focus byte)
- Removes `fb::PadRumble::addRumble`'s 10% minimum cross-motor floor so single-motor vibration stays clean

## 7. Audio
Fixes high-FPS engine, spatial, and node audio, replaces broken Headphone HRTF with a custom Planar-7.1 binaural DSP, fixes LFE routing, and guards EAAudioCore decoder crashes.

### 7.1. Engine, Spatial & High-FPS Audio Fixes
- Fixes `GinsuPlayer` engine and NOS synthesis above 30 FPS to prevent pitch stepping, negative slew counts, and buffer overflows
  - locks dynamic slew to `1/30` s (`33.33 ms`) so rapid rev sweeps do not step at 30 Hz above 100 FPS
  - clamps `mfSlewSamplesRemaining >= 0`, patches frequency-step accumulation, and caps sample counts at `223`
- Migrates `ClientListenerOffsetEntity` to `PostFrame` with race-free staging after `waitAudio` so the 3D audio listener updates smoothly at render FPS
- Interpolates 4-wheel tire and surface audio transforms in `ClientVehicleAudioLogicEntity` at `PostFrame` to eliminate 30 Hz tire-sound stutter
- Fixes high-FPS AudioGraph nodes and Doppler smoothing so effects, filters, echoes, and pass-bys behave identically to 30 FPS
  - `dt`-scales `WallTrackerNode`, `DynamicsGainNode`, `ParameterAutoNormalizeNode`, `ParameterSpikeFilterNode`, and `Sound::updateDoppler`
  - raises `ParameterFilterLpNode` and `LfoNode` `1/dt` clamps from `100 Hz` to `1000 Hz` so filters and LFOs do not run fast above 100 FPS
  - replaces per-frame bit shifting in `EventDelayNode` with a fractional 30 Hz tick accumulator that coalesces skipped bits on hitches
  - fixes `DeltaNode` idle-frame drops and window shrinkage so hood-view turbo blowoff, spool, overrun, and rev-limiter audio stop strobing
  - extrapolates `SamplerNode` playback position between 10 ms DAC mix ticks so traffic pass-bys do not cut or retrigger above 100 FPS
  - uses 64-bit active-set bitmasks on `EventDelayNode` and `SamplerNode` so idle and non-playing nodes skip locking completely
- Deduplicates `PostFrame` `VehicleEffectEntity` curve pushes within each 30 Hz tick so ignition and gearshift RPM modulation stop stacking
- Gates `AudioCoreManager::updateVoiceBudget` to 30 Hz to restore the intended 333 ms voice-culling median window
- Fixes Hideout UI audio starvation so menu sound effects no longer stall behind world streaming
  - pre-primes `Audio/UI/UI_Playback` waves at Priority 7 on blueprint load with a deferred barrier-clear scan in `SoundDataManager::update`
  - raises `AudioSettings` read-queue floors (`MaxReadIssueCount >= 16`, `MaxReadActiveCount >= 32`) to stop CAS I/O audio bottlenecks
- Fixes `SoundDataManager::update` WaveCache 8-bit LRU wrap inversion and unsigned `budget - used` underflow so wave eviction stays healthy
- Bounds `MusicManager::~MusicManager` and `EA::Audio::Core::System::shutdown` waits to 3000 ms so pending loads or disconnected USB/Bluetooth endpoints never hang exit

### 7.2. Headphone Binaural Surround & LFE Routing
- Replaces `HrtfEncoder::Process` with a custom Planar-7.1 binaural DSP engine for `Headphones` mode to restore accurate virtual surround
  - uses 64-tap diffuse-field-equalized 48 kHz HRIRs derived from SADIE II Subject D1 / OpenAL Soft for natural spatial cues
  - applies a 1400 Hz LR4 split-band crossover with low-band-only ITD pre-delays, SSE2 FIR convolution, surround early reflections, FTZ/DAZ + NaN guards, and a peak limiter + soft-clipper
  - bypasses Music, UI/HUD, Cinematics, and Voiceovers to dry stereo via `Send::Process` with click-free ramping, local VO sidechain ducking, and live Master/SFX gain tracking so non-world audio stays uncolored
- Fixes vanilla `MasterPatch_HP2` routing `LFEEffects` (`V26.P1`) to channel `5` (Far Rear Left) instead of channel `7` (LFE) so subwoofers work properly across all speaker modes

### 7.3. EAAudioCore Crash & Codec Fixes
- Adds EAAudioCore decoder and stability guards (`EaAudioCoreFix`) to eliminate audio thread crashes
  - guards ring-queue NULL dereferences across all 5 registered block decoders (`EaLayer3`/`L32P`, `PFN0`, `Xas1`, `P6B0`, `Esp0`)
  - patches `Esp0Decoder::decodeBlock` from `movsx` to `movzx` so Speex packets >= 128 bytes do not rewind the stream offset
  - guards NULL strategies in `SoundScopeManager::setScopeStrategy` and moves `m_elapsedSec` inside `ScopeCS` in `SoundScopeManager::update`
  - guards NULL `fileName` in `HwStreamSpsReader::ctor` and OOM NULL allocations in `FftConvolutionReverb::growSignalIRBuffer`

## 8. Photo Mode & Quick Snapshot
Adds a native Frostbite-UI photo suite, instant Quick Snapshot, camera rig with collision, post-FX/LUT/world/car controls, and supersampled EXIF-tagged PNG capture.

### 8.1. Triggers, Controls & Session Safety
- Adds Quick Snapshot (`F2` or `L3` tap < 350 ms) for instant HUD-free lossless PNGs and Photo Mode (`F2` or `L3` hold >= 350 ms)
  - suppresses gameplay keyboard, mouse, and gamepad inputs while active and adds a 300 ms exit release latch to prevent stuck controls
  - auto-switches UI prompts between PC and Controller based on live input activity
  - enforces safety gates with clean auto-exit on level unload, Hideout, disconnect, host migration, cutscenes, or popups
  - blocks pause input during AllDrive world-entry intros and letterbox cinematics so menus cannot break intros
  - pauses Solo Single-Player on entry, auto-switches to Live-Action mode in multiplayer, and supports `0.05x..1.00x` slow-motion in Solo SP
  - adds `MMB` / `L3` tap Focus-and-Recompose Lock (`AF-L` with car-local tracking and planar Z projection) in Auto mode and one-shot spot focus in Manual mode
  - uses lock-free inactive fast paths and cached `GlobalPostProcessSettings` pointers so Photo Mode adds near-zero overhead while closed

### 8.2. Camera Rig & World Collision
- Adds an Orbit and 6-DoF Free-Fly camera rig with Havok static-world collision for flexible framing without clipping through geometry
  - provides Orbit (`1.6..50 m`, off-center pivot pan, live car tracking) and Free-Fly (`50 m` tether) with speed modifiers and `+/-90 deg` Dutch roll
  - provides 11 35mm prime lenses (`14..200 mm`), FoV-scaled look sensitivity, exponential damping, and adaptive near-clip (`0.05..0.15 m`)
  - sweeps static world geometry via `GameWorld::physicsRayQuery` (filtering dynamic bodies) with surface sliding and bridge-safe ground clearance

### 8.3. Effects Drawer, LUTs & World Staging
- Adds a 3-tab native Frostbite Effects Drawer covering camera optics, color grading, and world/car controls
  - adds Camera tab controls for focal length, roll, aperture (`f/1.4..f/22`), `Auto`/`Car`/`Manual` focus (`500 m` disables DoF), vignette without edge blur, crisp 35mm film grain, full-res radial chromatic aberration, and lens flare
  - extracts all 20 shipped Redview County 3D LUTs read-only from game archives (`HP2.toc`/`HP2.sb`/`cas.cat`, respecting Frosty `-dataPath`) for native `0..100%` filter blending
  - scopes sentinel LUT lock/unlock interception strictly to `ColorGradingUpdater` so generic texture lock calls incur zero hook overhead
  - adds Color tab controls for LUT filter/strength, `1/3 EV` exposure (`-3.0..+3.0 EV`), tonemapper (`Default`/`AgX`/`GT7`/`Linear`, with `Linear` forcing native `TonemapMethod_Linear` without filmic transition flashes), bloom, saturation, contrast, RGB tints, and hue shift
  - adds World & Car tab controls for camera mode, pause, slow-motion, time of day, rain, snow, independent GPU car wetness, driver visibility, lights, Cop-only sirens, live-probed active aero/airbrake states, composition guides (`Rule of Thirds`, `Golden Ratio`, `2.39:1`, `4:5`), capture scale, and reset
- Adds pause-safe world staging, car controls, culling bypass, and LOD0 locking so shots stay consistent while paused
  - streams Time of Day bundles without black flicker, fixes `blendVE` `0/0` NaN and resident-bundle VE bugs, evaluates live sun/moon tracks while paused, and restores SP/MP time cleanly
  - pumps weather emitters while paused and injects live `WetCarAmount` shader params independently of road reflections
  - hides/shows only the local player's driver and bypasses the `15.8 m` cull when visible so telephoto shots keep the driver
  - updates lights, sirens, and active aero synchronously and pumps `SequenceEntity` and flap trackers so wings move immediately while paused
  - bypasses frustum, distance, screen-size, and Hi-Z culling on the player car (excluding Envmap), forces close-up visibility, and locks player-car meshes to `minResidentLod` (LOD0)

### 8.4. Native UI & Lossless PNG Capture
- Builds a 4-layer native Frostbite UI persistently hosted in `UI/Flow/Logic/FadePrefab` so Photo Mode survives crashes, wrecks, busts, and Hideout transitions
  - hides driving HUD and 3D AR waypoints while active and hides Photo Mode UI completely during capture
  - renders composition guides, exact-crop letterbox bars, a gliding optical compass with dynamic DoF iris bar, and a center reticle with rotating artificial horizon and green level lock
  - uses vanilla 6-layer animated selection panels, context-aware PC/Xbox footer prompts, toast banners, shutter flash, and native Frostbite UI sounds
- Captures HUD-free lossless 24bpp PNGs pre-resample and post-AA across all 12 AA x Scale combinations on a background WIC thread
  - supports temporary `150%`/`200%` supersampling with `IDXGIAdapter3` VRAM guards (stepping down gracefully to prevent OOM) and SMAA T2x convergence settle
  - optionally center-crops to active `2.39:1`/`4:5` guides, writes atomically to `Documents\Ghost Games\Need for Speed(TM) Rivals\Screenshots\`, and embeds W3C PNG `eXIf` / EXIF 2.32 camera metadata

## 9. Settings Menus & Native UI
Expands and reorders Frostbite's native Settings menus, restores hidden PC and Audio controls, and updates binding and Extras screens.
- Reorders the main Settings hub to PC-first order (`GAME`, `PC SETTINGS`, `AUDIO`, `CONTROLS`, `KEYBOARD`, `EXTRAS`, `EXIT GAME`) for faster navigation
- Expands `GAME` Settings with 5 live mod controls (`Impulse Triggers`, `Stick Deadzone`, `Skip Intro`, `Pause in Single-Player`, `Discord Rich Presence`) wired to `Reset to Default`
  - synthesizes a native scrolling schematic past 9 rows and fixes staggered entrance cascades, offscreen flash gradients, and stray audio ticks
- Overhauls `PC SETTINGS` into a unified up-to-23-row layout wired to `Snapshot`/`Apply`/`Revert`/`RestoreDefault`
  - adds 3-way `Window Mode`, `VSync`, dynamic `Limit FPS` (with VRR cap, native Hz, and fixed selector behavior), hardware-gated `AMD Anti-Lag 2` and `NVIDIA Reflex`, conditional `Upscaler Quality` (replacing `Resolution Scale` under FSR 3/4), `Resolution Scale`, conditional `Sharpness` slider (`0%..100%` for FSR 3/4 and SMAA T2x below 100%), `Graphics Preset` (including `Unleashed` and auto-detection), `Anti-Aliasing` (with dynamic runtime FSR version labels), and `Tonemapper`
  - fixes `PC SETTINGS` entrance cascade animations so hidden rows are skipped without cadence gaps and dynamically added rows (`Upscaler Quality`, `Sharpness`) animate cleanly in visual order
  - restores hidden `Texture Quality`, `Mesh Quality` (default `Ultra`), `Terrain Quality`, and `Undergrowth Quality` (default `Ultra`)
  - extends `Lighting Quality` (`+Unleashed`), `Reflection Quality` (`+Unleashed`), and `Ambient Occlusion` (`+HBAO Full`, `+GTAO`)
  - clamps extended enum tiers to stock-safe values when saving `PROFILEOPTIONS_profile` so removing the mod never crashes vanilla `NFS14.exe`
  - fixes missing `< >` selector arrow opacity refreshes across all selectors and `Screen Resolution`
- Restores `Master Volume` (`0%..100%`) and 4-mode `Speakers` (`Stereo`, `Headphones`, `5.1 Surround`, `7.1 Surround` with 2-channel hardware fallback) in `AUDIO` Settings wired to `Reset to Default`
- Adds a `RIVALS UNLEASHED` entry in `EXTRAS` opening a cloned native 4-chapter page
- Un-hides the `L3` controller diagram callout (`"Photo Mode"`) with a synthesized 23-dot leader line
- Appends a virtual rebindable `Photo Mode / Quick Snapshot` row to `KeyboardWidget` supporting native key capture, `Reset to Default`, and `Save`
- Adds localized help descriptions for all added/restored options and restores/polishes vanilla `Audio Dynamics` and `Headlight Shadows` descriptions
- Pre-filters blueprint asset names before acquiring locks in `SettingsMenuBlueprints` to eliminate lock contention during world streaming

## 10. Gameplay, Pause, Loading & Saves
Adds native Single-Player pause, intro skipping, faster loading, save integrity protection, and gameplay bugfixes.

### 10.1. Native Single-Player Pause
- Adds native Single-Player simulation pause (`SinglePlayerPauseFix`) so opening the Pause Menu freezes gameplay in solo sessions
  - enforces a 5-factor Solo SP gate (joining `serverJob` and locking `ServerPeer::m_connectionsLock`) so multiplayer and Hideout never pause
  - defers pause entry up to 2000 ms while `UI/Flow/FadeWidget` is active so pausing during crash resets never freezes on a black screen
  - pauses world audio via `MixManager` (keeping `UI/HUD`, `UI_FullScreen`, and `Music` alive) and fades non-`'Pau0'` Ginsu engine voices over 5.33 ms to avoid pops or buzz
  - selectively pumps UI-menu schematic entities and 8 singleton UI/map updaters (including `LetterBox`, synchronous A* GPS routing, destination tracker, and POI providers) so Pause Menu, Map, GPS, and Settings stay responsive
  - freezes `SessionClock::getTime` virtually across Client and Server clocks so timers stay paused without breaking MP sessions
  - scales `SessionClock::getTime` by Photo Mode slow-mo `TimeScale` so railed traffic, weapon, pursuit, and HUD timers slow down proportionally
  - skips clock locks and `ServerPeer` probes during normal unpaused driving to minimize per-frame hook overhead

### 10.2. Intro Skip & Video Playback
- Adds boot intro skipping and fixes video playback bugs (`IntroSkipFix`) without touching Career or story cutscenes
  - makes the boot logo and opening intro skippable by any key, mouse button, or controller input (removing AttractScreen's 4.0 s delay on manual skip and blocking input bleed)
  - adds instant `Skip Intro` auto-skip with native AttractScreen bypass and seamless `LogoLoop` background handoff
  - serializes `VideoSlot` `update`, `render`, `renderToRect`, `applyAspectViewport`, `stopAndFireDone`, and `queuePlay` calls to fix high-FPS `moviePlayer` UAF crashes, guards null `moviePlayer` on pause toggle and aspect updates, and removes the redundant DX11 thread-ownership lock in `VideoSlot::stopAndFireDone` to eliminate teardown stalls and AB-BA lock inversion
  - forces synchronous movie stops on shutdown and drains `MovieAsyncUnloader` in `MovieSubsystem::~MovieSubsystem` to eliminate exit UAF crashes
  - removes `MoviePlayer2::selectCurrentFrame`'s 30 FPS `targetFrame++` hack to eliminate high-FPS video cadence judder
  - uses atomic lock-free fast paths in `UISystem::update` once startup intro entities unload to eliminate per-frame UI hook overhead

### 10.3. Faster Loading & Asset Streaming
- Accelerates LZ4 and CAS bundle decompression (`Lz4FastDecoder`) with an SSSE3 `LZ4_decompress_safe` replacement and a lazy persistent worker pool (up to 4 threads including caller) parallelizing multi-block `CasDecompressJob::runSync` batches
- Accelerates loading and asset streaming (`LoadingFix`) to reduce load screens and UI mount hitches
  - replaces `CasBundleReadManager`'s per-frame pump with a self-chaining `JobManager` worker using sync in-place LZ4 decompression and wake hooks (16 ms slice during occluded loading or shard 0 bundle work, 4 ms otherwise)
  - fixes `AsyncIoManager` lost wakeups (`ioThreadLoop` pending check and `closeChannel` CV signal) and wakes the CAS worker directly on I/O completions
  - intercepts `GameTime` Mode 0 wait stalls during occluded loading screens to throttle redundant Present frames so bundle loading runs at full speed
  - replaces `FileSuperBundleManager::updateConfig`'s quadratic `cas.cat` SHA-1 index sort with an `O(N log N)` sort
  - pipelines `ServerSubLevel::step` with 16-deep lookahead pre-requests and same-tick ready pops
  - accelerates local loopback `PacketSocket`, `TimeSync`, zero-`dt` handshake pumping (`Main::waitForServerJob`), and solo `ServerGameplayEntity` sync countdowns (`5.0 s -> 0.05 s`) while leaving remote AllDrive UDP connections untouched via per-peer route checks
  - separates occluded loading bursts from live driving/Garage (`TextureStreamingSettings` `4 -> 64 [drive=32]`, `MeshStreamingSettings` `4 -> 16`, `TerrainStreamingSettings` `8 -> 64 [drive=16]`, and `OnlyWantedInPool = 0` spare-pool prefill outside loading bursts)
  - replaces 5-10 ms OS-quantum `fb::Thread::sleep` calls across 8 synchronous bundle-load polling loops with alertable `SleepEx(0, TRUE)` and `SwitchToThread()`
  - removes `UiLoadingScreen::show` and `::hide` 300 ms + 300 ms artificial holds and caches `LoadingScreenHost` in Compartment 2 across transitions

### 10.4. Save Hardening & Recovery
- Hardens save games and adds automatic `.backup` recovery (`SaveIntegrityFix`) to prevent lost progress and save crashes
  - serializes `Win32MemoryCardManager` I/O and writes `_header`, body, and `_profile` atomically via `.ru_tmp` + `FlushFileBuffers` + `MoveFileExW`
  - updates CRC32-verified `.backup` copies from valid saves and recovers missing, truncated, or corrupt files without misclassifying transient OS lock errors
  - rejects `< 4`-byte files to prevent unsigned underflow ~4 GB OOM crashes and updates `entryExists` to recognize valid backups
  - queues overlapping `Save` requests while `m_isSaving != 0` to prevent dropped saves, >= 700 KB leaks, and `ProfileOptionsManager` lockout
  - adds a synchronous save fallback if `SaveThread` creation fails and drains queued saves cleanly on teardown
  - speeds up CRC32 with a 256-entry lookup table, skips redundant `.backup` flushes while preserving live-save durability, and skips locks on idle `update` ticks

### 10.5. EMP Targeting & Event Spawner Fixes
- Fixes stuck EMP lock-on HUD and audio (`EmpTargetingFix`) when attackers are busted, wrecked, or despawned
  - cancels active lock-ons in `ClientTargetingEntity::update` when the attacker is no longer operational
  - clears victim locks on `ServerTargetingEntity` despawn and driverless `ServerLockOnComponent::clearLock`
  - adds a 0.5 s victim-side `ClientLockOnComponent` stale-lock watchdog for unmodified vanilla MP peers
- Fixes Hot Pursuit launch aborts under Heat-4 or full ambient AI budgets (`EventSpawnerFix`)
  - overrides SP AI-racer and HP AI-cop spawn vetoes and removes the 3 s dead wait on 0-slot AI spawns
  - bypasses FreeRoam wait timeouts caused by aggroed cops, handles 15 s timeout and 0-participant launch fallbacks, and replaces `-NaN` centroids with the player's start position

## 11. Online, Networking & Discord Rich Presence
Handles offline sign-in, in-process Blaze forwarding, multiplayer packet pacing, online parser security fixes, and Discord Rich Presence.
- Bypasses dead EA `00090005` server shutdown boot popups via native offline singleplayer sign-in while preserving local saves and DLC
  - probes `gosredirector.ea.com` asynchronously (ignoring dead `159.153.0.0/16` EA IPs and unlistening loopback entries via live port `42127` checks) so custom servers like TurboRivals sign in automatically
- Forwards 7 Blaze hostnames in-process via `WS2_32.dll!gethostbyname` IAT (`BlazeRedirector`) so custom servers work without editing Windows `hosts`
- Fixes AllDrive multi-peer high-FPS packet flooding (`EnginePeer::sendPackets`) by keeping multi-peer hosts on `dt`-paced send timers
- Moves `ClientSessionStatsEntity` from `PostFrame` to `PostSim` (30 Hz) to cut 2x-8x redundant FreeDrive CPU work
- Fixes online, XML, JSON, DIME, and Origin Rich Presence bugs (`IntroSkipFix`) for security and stability
  - patches `Blaze::QosManager::qosCallback` from `or` to `test` so uncontacted QoS probes stop corrupting external IP/port state
  - bounds-checks `Blaze::Xml2Decoder::startElement` stack depth (`< 31`) and clamps `DirtySDK::QosApiParseFirewallResponse` `numinterfaces` (`[0, 2]`) against remote heap overflows
  - fixes `Blaze::HttpProtocolUtil::getContentTypeFromMimeType` length mismatch (`0x17` to `0x11`) for `"application/heat;"`
  - adds 6 `EA::XML::XmlReader` guards breaking malformed-input infinite loops and preventing OOM NULL dereferences and uninitialized decoder calls
  - fixes `EA::Json::JsonDomReader::CreateNode` leaking nodes on invalid event types
  - fixes `DIME::DimeManager::enqueueEvent` OOM/overflow leaks and throttles `DIME::DimeDisconnectedState::handleEvent` reconnect polling to a monotonic `3367 ms` interval
  - replaces `OriginRichPresenceManager::update`'s wall-clock cooldown with a monotonic 60 s `GetTickCount64()` timer
- Adds Discord Rich Presence over pure-Win32 overlapped named pipes (`SECURITY_ANONYMOUS`) to display live Redview County activity, faction, car, and nearby player count
  - bridges native Origin Rich Presence for multiplayer counts and provides a full offline solo formatter caching the vehicle-ID-to-SID tree

## 12. Vanilla Bugfixes & Engine Stability
Fixes shipped physics, camera, particle, breakable debris, open-world streaming, terrain, renderer, and Scaleform bugs and crashes.

### 12.1. Physics, Slow-Mo & Havok Fixes
- Fixes slow-motion, VFI-skew, and shipped physics bugs so gameplay and slow-mo behave accurately
  - replaces `RaceCarChassis::solveSuspensionCore`'s `0.3 + 0.008 / subDt` filter with exact exponential `1 - 0.22^(60 * subDt)` under slow-mo or hitches so parked suspension stays stable without passing raw raycast noise
  - patches `RaceCarChassis::solveSuspensionCore`'s damper blowoff cliff to clamp to `maxForce` instead of dropping to zero
  - scales continuous `ClientForceFieldEntity` impulse by `dt * 30`, fixes `ClientVehicleWeaponEntity`'s hardcoded `0.033f` bypass (stopping 20x ESF slow-mo impulse), and fixes Cop Shock Ram `1/sqrt(0)` NaN/+Inf crashes
  - fixes ForceField `SimplePhysicsEntity::applyForce` debris `dt` handling so Mode-0 debris is not double-scaled and Mode-1 Shockwave debris keeps full slow-mo impulse
  - substitutes live Havok `centerOfMass1` and live `IRaceVehicle` body transforms in ForceField, Shockwave, EMP, and Stun Mine impulse paths to eliminate VFI lever-arm spinouts
  - guards `LocalYEffectScalar == 1.0` div-by-zero in `ClientVehiclePhysicsModifierComponent::applyImpulse` to prevent NaN impulses
  - converts `RaceVehicleContactListener::decayPostStep` to exponential decay paired with `(1 - r) / 0.1` scaling on persistent `lateralShoveDelta` to stop 4x-19x slow-mo shove explosions
  - scales `WheelNFS::integrateSpinFixed30Hz` by `TimeScale / 30` and scales `hkpKeyFrameUtility::applyHardKeyFrame`'s hardcoded `30.0f` inverse-`dt` so wheels and keyframed vehicle collision shells stay synced in slow-mo
  - fixes vanilla `ClientNOSComponent::consumeNos` applying `dt` twice so NOS stops losing thrust in slow-mo or spiking on frame hitches
  - scales all 11 live hardcoded `1/30f` `SimpleUpdater_*::tick` updaters by `TimeScale` so targeting, helis, jumps, DNF handlers, AllDrive, POIs, billboards, and gameplay events step properly in slow-motion
  - clamps Attack Helicopter flight PID `dt * 30` alpha to prevent flight-path divergence on frame hitches
- Fixes Havok physics engine bugs and multi-threading bottlenecks (`HavokPhysicsFix`) to reduce tunneling, contention, and physics frame time
  - patches 4 `hkMotionUtil` runaway/NaN velocity resets to write zero instead of injecting `(1.0, 0, 0, 0)` drift and spin
  - raises `hkpWorldCinfo::m_sizeOfToiEventQueue` from `250` to `1024` to reduce CCD tunneling during pileups and breakable cascades
  - enables 1-2 multi-threaded worker threads on Client and Server Havok worlds (serializing `RaceVehicleContactListener` and `MassThresholdContactListener` safely) to speed up physics stepping
  - replaces 6 bus-locking `lock xadd` spin polls in `HavokAsyncStepper` and 2 in the AI Worker with read-only TTAS loads to eliminate cross-core cache-line contention
  - splits Client Effect-world collision quality slots in `HavokSecondaryWorld::ctor` and `SimplePhysicsEntity::addToWorld`, moving whole colliding `ClientDynamicModelEntity` props to unused slot `8` (`MOVING` against vehicles and static geometry, `DISCRETE` against dynamic/self) while keeping `DebrisCluster` shards on slot `3` with `DEBRIS_SIMPLE_TOI` against vehicles for non-recursive swept hits, zeroes vehicle `secondaryBody` friction and restitution to match `primaryBody`, raises colliding prop/shard `m_maxAngularVelocity` from `4.025` to `50.266 rad/s`, and enforces aerodynamic damping floors (`0.5 /s` linear, `1.5 /s` angular)

### 12.2. Camera, Wheel, Loose-Part & Particle Fixes
- Fixes Hideout origin snaps and 16 shipped Cinebot and ExternalDriving camera bugs
  - suppresses redundant `Start` events in `CinebotStateLogicEntity::onEvent` so settings submenus stop resetting Racer Hideout sweeps or snapping Cop Hideout cameras to `(0, 0, 0)`
  - clamps landing-bounce pitch alpha and impact shake decay to `[0, 1]` to prevent overshoot and negative-intensity flips
  - fixes `ExternalDrivingControllerEntity::onCollisionImpulse` multiplying by `dt` twice (stopping slow-mo collapse and 36x hitch whips)
  - fixes `ExternalDrivingControllerEntity::updatePitchAndGradient` braking dive, quadratic gradient smoother (using exponential `1 - 0.60^(dt * 30)`), and landing bounce scaling
  - fixes `HighSpeedCameraShake` upward pitch drift, restores lost Z-axis state in `CameraWobbleShake`, and fixes asymmetric `OutwardsDamping` in `CameraGameplayShake`
  - lowers `CameraGameplayShake::update`'s `0.001f` skip guard to `1e-6f` and re-clamps substep `dt` per iteration so deep slow-mo never freezes shake and partial frames never overshoot
  - scales `TorusTransposerEntity` by active Cinebot `dt` and replaces its linear spring solver with exponential `1 - (1 - w)^(dt * 30)` to stop 20x slow-mo spin and 2.44x spring lag
  - clamps `ExternalDriving` spring, FOV, and `dt * 7.2`/`dt * 6.0` hitch lerps against inversion and replaces `[-240*dt, +240*dt]` longitudinal spring clamping with fixed `[-8, +8] m`
  - guards zero-`dt` divisions in `CinebotDamperEntity` against pause NaNs, guards zero-duration divisions in `CameraFovController::update`, and fixes `CameraCloudControllerEntity`'s `33.0f`-second clamp typo to `0.033f` seconds
  - syncs live viewport aspect ratio into `ClientCameraView::m_renderView` and `buildFrustum` to eliminate 4:3 VFX culling at 16:9 and ultrawide resolutions
  - resets `GameViewDesc.m_prevView` on active camera switches to prevent 1-frame motion-blur and temporal reprojection spikes
- Fixes wheel visual, turbo FX, and loose body-part bugs
  - gives FL and FR wheels independent steer smoothing states in `RaceVehicle::updateWheelVisuals` with exponential `dt` decay to eliminate asymmetric front steering
  - fixes wrong active-flag offsets (`+0x609/+0x611` to `+0x60A/+0x612`) in `ClientFxComponentProxy::updateTurboAndAccessoryEffects`
  - scales `LoosePartConstraintState::stepHingePendulum` wind flutter by `dt * 30` so damaged hoods, doors, and bumpers do not slam at high FPS
- Fixes high-FPS particle emitters and thread safety
  - fixes `< 1 m` ribbon spawn dropouts in `SpawnRibbonRate_dist` and adds ring-buffer pressure throttling plus stale-distance clamping
  - compensates ribbon lifetime at high FPS and clamps `EfNormTime` to `[0, 1]` across simulate and quad builders so ribbons fade cleanly
  - converts `EmitterInstance::postStep` `LifetimeFrameCount` to 30 Hz time-based counts so emitters do not cut off early above 30 FPS
  - `dt`-scales bounding-box center EMA across Ribbon, QuadPoint, and Mesh emitters to keep culling bounds accurate
  - scales `PtTurbulance` white-noise RMS by `1 / sqrt(dt * 30)` and isolates `PerlinNoiseParams` into 256 OS TLS slots to eliminate multi-threaded data races in `PerlinNoise3D::sample`
  - scales motion-stretched rain, snow, and spark streaks by `(1/30) / realDt` and extrapolates per-view camera motion with cut guards so streaks keep authentic 30 FPS length
  - fixes `LightEffectEntity::update` looping blink-off when `StartDelay > 0` and locks random flicker to 30 Hz so emergency, fire, and spark lights stop strobing at high FPS
- Improves breakable props, destruction budgets, and flying debris so impacts feel responsive at high FPS
  - raises detached vehicle-part (`ClientPartComponent`) launch-speed cap from `80 mph` to `~246 mph` (`110 m/s`), skips premature `applyClampedDetachedVelocity` velocity/scatter overwrites on colliding roadside breakables and debris clusters so Havok swept TOI resolves impact directly, and raises Havok debris activation budget from `2..6` to `8..16` pieces/frame
  - reorders `DebrisManager::update` to poll Havok transforms before pushing mesh instances to eliminate 1-frame render lag
  - seeds `DebrisManager::pollPhysicsTransforms` stack transform from the entity's existing transform on skipped polls so uninitialized stack data never overwrites debris
  - replaces `O(N^2)` sorted-vector erases in `DecalManager::flushDeferredDestroys` with `O(N + D log D)` sorting and single-pass compaction under the same exclusive SRWLOCK
  - bounds `DeferredMemberCreator` and `DeferredMemberDestroyer` under a shared frame-keyed QPC budget with overshoot amortization above 60 FPS and adds capacity loop guards on `ClientStaticModelGroupEntity` to prevent destruction spikes and infinite loops

### 12.3. Streaming, Terrain, Renderer & Scaleform Fixes
- Fixes `CasBundleCache` streaming UAF and cursor races to eliminate open-world streaming crashes
  - locks bundle lookups and refcount-pins `CasBundleBuffer` instances with deferred eviction so concurrent threads cannot free active buffers
  - stops live cursor stomping and isolates per-`SubStream` cursors in an O(1) shared-lock hash map using overlapped explicit-offset `ReadFile` I/O
- Optimizes and stabilizes Enlighten global illumination (`EnlightenFix`) to eliminate VRAM corruption and render-thread stalls
  - initializes streaming Enlighten GI atlas textures (`0x00` chroma/luma, `0xFF` direction) in `EnlightenDatabase::ctor` to eliminate cyan/pink distant-mountain VRAM corruption
  - replaces blocking spotlight visibility `MAP_READ` calls with a 4-slot async staging ring so `Dx11Render` never stalls waiting on the GPU
  - defers radiosity atlas uploads by up to 3 frames when the solver job is still running and joins in-flight jobs in `EnlightenRuntime::~dtor` and `removeDatabase` to prevent stalls and UAFs
  - caches `Enlighten::DetectCpuSimdFlags` once with `_xgetbv(0)` OS AVX validation to avoid redundant `cpuid` execution during radiosity solves
- Fixes vegetation, vehicle rendering, ColorGrading, world teardown, and DX11 RHI bugs (`VegetationFix`, `PhotoModeWorld`, `PhotoModeEffects`, `RendererParticleFix`, `Dx11RhiOpt`)
  - fixes missing parentheses in `VegetationRenderer::computeLodDissolveFactor`, bounds and corrects the `VegetationSystem::clientUpdateJobWorker` deactivation loop to stop `m_clientSimState` leaks, and fixes `breakPartAndSpawnPhysics`'s `or cl, 4` typo to `test cl, 4`
  - deduplicates per-frame in-place vehicle SH probe scaling in `VehicleRenderHandler::selectLod` across multi-pass views and zeroes the 4 uninitialized trailing bytes of the 16-byte stencil descriptor in `submitVehicleMesh`
  - clamps `ColorGradingState::update_chunk2` and `update_chunk3` LUT copies to 8 entries to prevent stack buffer overflows
  - guards NULL and expired weak-pointer dereferences in `ClientLightComponent::onUnspawn`, `ClientLensFlareComponent::onUnspawn`, and `ClientStaticModelGroupMember::destroyRenderInstances`
  - passes the populated `D3D11_UNORDERED_ACCESS_VIEW_DESC` for texture UAVs in `DxRenderRwBufferView::ctor` and guards NULL output/screen pointers in `Dx11SwapChain::createSwapChain` and `handleWindowMessage`
  - guards `ShaderParamsComponentCreator::create`'s 16-slot array overflow and `EffectManager::getOrCreatePoolSlot` empty pools
  - syncs `MeshModel::setTransform` from `ClientDynamicModelEntity::onTransformChanged` and applies `fabs()` on `ClientStaticModelEntity::ctor`'s scale-deviation flag check
  - fixes `TiledLightsFix`'s `GBufferLayout` (`+0x188`) gate so `DeferredPointLightCS` runs on retail layout `1` and fixes `SafetyHook::execute_while_frozen` to use a stack buffer so boot hook installation never deadlocks on the process heap lock
- Adds progressive `_mm_pause` -> `SwitchToThread` backoff to `JobManager::waitForJobImpl` when work-stealing finds no job and replaces immediate `Sleep(1)` stalls in timed intra-process `EA::Thread::Mutex::Lock` calls with `_mm_pause` -> `SwitchToThread` -> `Sleep(1)` backoff
- Clones validated NavPower `.bfx` resources into 64-byte-aligned persistent shadows on `bfxSpace::AddResource` in a single pass and frees them only after `RemoveResource` unlinks to eliminate high-FPS AI Worker Thread UAF crashes
- Replaces `GenericEntityRenderer::collectDrawLists`'s unchecked 256-entry stack buffer with a two-pass arena allocation and OOM NULL guard to prevent stack buffer overflows
- Guards and paces `TextureStreamingManager` and `MeshStreamingManager` (`StreamingPoolFix`) to stop overflow crashes and driving upload hitches
  - compacts `TextureStreamingManager` dual-ended watermarks on unregister and register overflow, bounds-checks the pending upload queue, and rejects invalid handles on unregister
  - fixes `TextureStreamingManager::processPendingUploads` bypassing its byte budget on sync creates and paces driving uploads to 16 creates, 16 MiB, and 1.5 ms per frame while keeping loading bursts uncapped
  - adds direct-to-wanted multi-mip stepping in `TextureStreamingManager::update_chunk6` with zero-eviction spare-pool prefill protection
  - bounds-checks `MeshStreamingManager` `m_meshSlots` (2,048) and `m_pendingStreamIn` (2,048)
- Hardens terrain virtual texturing and streaming for high FPS and high-speed driving
  - scales `TerrainTextureTree` and `TerrainStreamingTree` tile-retirement wait counts by render FPS (`6..20` frames) in Garage and driving (dropping to `2` frames during occluded loading bursts) so the CPU never overwrites tiles the GPU is still sampling
  - enforces high-FPS `VisualTerrainSettings` and `TerrainStreamingSettings` job/buffer floors to eliminate streaming stalls
  - caps `PatchSlotCount` at `736` (preventing `evictUnusedTiles` stack overflow) and `TextureClodFrameCount` at `15` (preventing 4-bit wrap)
  - zeroes `TerrainIndirectionTexture::init` CPU mips, initializes finite `-1e9f` cascade origins, and self-heals non-finite origins in `TerrainVtIndir` so clipmap population never stalls
  - `dt`-scales `VisualTerrain::update`'s camera velocity EMA and caps its LOD-center extrapolation divisor at `>= 1/30` s so terrain LOD extrapolation stays accurate above 30 FPS
- Fixes Scaleform AS2 memory-safety crashes and driving HUD CPU overhead (`ScaleformFix`)
  - caps `GASMovieClipProto::BeginGradientFillImpl` stop counts at `0xFFFF` and bounds/null-checks sparse AS2 gradient arrays
  - verifies a NUL terminator in `GASActionBuffer::ProcessDeclDict` before `CreateString` calls `strlen()`
  - paces driving HUD `GFxMovieRoot::Advance` to 60 Hz above 65 FPS while keeping `Display()` every frame and running menus, Hideout, Pause, Photo Mode, and loading screens at native render FPS
  - fixes zero-height vertical hairlines in `RaceUI::drawFillBox`, stops `ClientUIThreatLocatorWidget::render_chunk2` from overwriting scaled mirror height with raw RT pixel height, guards empty `BitmapSequence::render` arrays, and caps `TruncatableTextField::syncTruncatedText` truncation loops
  - pins layer 0's owning `SmartRef` across `UISystem::onViewportResize` and `setSafeArea` and guards zero-height division in `VideoSlot::applyAspectViewport`
  - fixes `UIRenderBackend` blendOp and stencilPassOp dirty-bit masks, flushes batches before `UIRenderer::setRenderTarget`/`popRenderTarget` (with empty-stack guard), and guards `UIRender::endDepthTestedUI` underflow
  - uploads only newly appended VB/IB tail bytes via `D3D11_MAP_WRITE_NO_OVERWRITE` when `UIRenderBackend::uploadRingBuffers` runs multiple times in the same frame

## 13. Diagnostics & Logging
Provides crash unwinding, frame-stall detection, deadlock-safe logging, and SEH fault tracking.
- Detects legacy `FramerateUnlocker.asi` or pre-existing JMP hooks on `ExecutionContext::ctor` (`0x14016860D`) on boot and logs a flushed error listing conflicting files to remove
- Copies up to 8 KB (1024 words) of raw stack under SEH when a stalled thread is suspended inside `ntdll` and resumes immediately without touching `LdrpInvertedFunctionTableSRWLock`
  - retries busy threads (>= 50 ms in the 250 ms sample) up to 3 times (3 ms apart) to catch an exact unwind outside `ntdll`, and otherwise scans the captured stack post-resume for Zydis-validated `CALL`-preceded executable image return addresses (marking `d3d11` and `RivalsProfiler` frames as relevant)
- Arms an `UnhandledExceptionFilter` crash unwinder regardless of `HangWatchdog` so unexpected crashes always log symbolized stack traces, disassembly, registers, and fault info
  - resolves loaded module basenames safely via pre-cached bounds and `GetModuleFileNameA` and includes a static-buffer fast path for `EXCEPTION_STACK_OVERFLOW`
- Runs a configurable 4.0-second frame-stall watchdog (`HangWatchdog`) to diagnose rendering hangs with per-thread CPU deltas, disassembly, and ntdll-safe 24-frame stack unwinds
- Logs timestamped output to `RivalsUnleashed.log` next to `RivalsUnleashed.asi` (falling back to the game folder if unavailable) with 250 ms batched `Info`/`Debug` flushes, immediate `Warn`/`Error` flushes, deadlock-safe direct Win32 crash appends, and per-`FaultSite` SEH fault summaries on clean detach
- Provides an opt-in standalone `RivalsProfiler.asi` plugin (`profiler` CMake target, excluded from default shipping builds) that attaches to `RivalsUnleashed.asi` via the C-ABI `ProfilerBridge` or runs standalone on vanilla `NFS14.exe`
  - includes Tracy profiling, a live HUD overlay with upscaler telemetry, engine and GPU pass timing probes (including dynamic envmap sub-stages `EnvGeom`, `EnvSky`, `EnvCopy`, `EnvReproj`, and `EnvMips`), CSV frame dumps, an `F7` live GPU buffer viewer (MVs, dynamic/cam tags, reactive mask, motion blur tiles, GTAO, depth, G-buffer, upscaled output/diff, FSR debug view), and a `Ctrl+F7` Halton(2,3) jitter toggle
