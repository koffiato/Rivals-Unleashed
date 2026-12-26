# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20)

project(RivalsUnleashed VERSION 1.5.1 LANGUAGES C CXX ASM_MASM)

set(RU_VERSION_PRERELEASE "")
if(RU_VERSION_PRERELEASE STREQUAL "")
    set(RU_VERSION_STRING "${PROJECT_VERSION}")
    set(RU_VERSION_IS_PRERELEASE 0)
else()
    set(RU_VERSION_STRING "${PROJECT_VERSION}-${RU_VERSION_PRERELEASE}")
    set(RU_VERSION_IS_PRERELEASE 1)
endif()

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core/Version.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/core/Version.h
    @ONLY
)
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/packaging/ReadMe.txt.in
    ${CMAKE_CURRENT_BINARY_DIR}/generated/ReadMe.txt
    @ONLY
)

if(NOT WIN32)
    message(FATAL_ERROR "RivalsUnleashed only supports Windows.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "RivalsUnleashed requires an x64 (64-bit) Windows target.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(RU_INTERMEDIATES_DIR "${CMAKE_BINARY_DIR}/intermediates/$<CONFIG>")
set(RU_STAGING_DIR "${CMAKE_BINARY_DIR}/$<CONFIG>")

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}")
set(CMAKE_PDB_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}")
set(CMAKE_COMPILE_PDB_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}")

if(MSVC)
    add_compile_options(
        $<$<COMPILE_LANGUAGE:C,CXX>:/W4>
        $<$<COMPILE_LANGUAGE:C,CXX>:/EHsc>
        $<$<COMPILE_LANGUAGE:C,CXX>:/MP>
        $<$<COMPILE_LANGUAGE:C,CXX>:/Zc:threadSafeInit->
        $<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release>>:/O2>
        $<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release>>:/Gy>
        $<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release>>:/Gw>
        $<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release>>:/GL>
    )
    add_link_options(
        $<$<CONFIG:Release>:/LTCG>
        $<$<CONFIG:Release>:/OPT:REF>
        $<$<CONFIG:Release>:/OPT:ICF>
    )
endif()

# Third-party: SafetyHook + Zydis
add_library(safetyhook STATIC
    external/safetyhook/safetyhook.cpp
    external/safetyhook/Zydis.c
)
target_include_directories(safetyhook PUBLIC
    ${CMAKE_SOURCE_DIR}/external/safetyhook
)
if(MSVC)
    target_compile_options(safetyhook PRIVATE /w /Zc:threadSafeInit-)
    set_target_properties(safetyhook PROPERTIES
        STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>"
    )
endif()

function(ru_configure_static_lib target)
    target_include_directories(${target} PUBLIC
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_CURRENT_BINARY_DIR}/generated
        ${CMAKE_SOURCE_DIR}/external/safetyhook
    )
    target_compile_definitions(${target} PUBLIC
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS
        UNICODE
        _UNICODE
    )
    if(MSVC)
        set_target_properties(${target} PROPERTIES
            STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>"
        )
    endif()
endfunction()

# Layer 0: shared core primitives compiled once for both RivalsUnleashed.asi and RivalsProfiler.asi
add_library(ru_core_base STATIC
    src/core/Callbacks.cpp
    src/core/Logger.cpp
    src/core/Memory.cpp
    src/core/SehMemory.cpp
    src/core/HookTransaction.cpp
    src/core/RuntimeState.cpp
)
ru_configure_static_lib(ru_core_base)
target_link_libraries(ru_core_base PUBLIC
    safetyhook
    user32
    gdi32
    shell32
    ole32
)

# Layer 1: mod configuration and diagnostics (zero upward dependencies)
add_library(ru_core STATIC
    src/core/Config.cpp
    src/core/HangDebugger.cpp
    src/core/ProfilerBridge.h
)
ru_configure_static_lib(ru_core)
target_link_libraries(ru_core PUBLIC ru_core_base)

# Shared D3D11/HLSL helper library (zero Frostbite/feature dependencies; linked by profiler too)
add_library(ru_d3d11_util STATIC
    src/display/D3d11Helpers.cpp
)
ru_configure_static_lib(ru_d3d11_util)
target_link_libraries(ru_d3d11_util PUBLIC
    ru_core_base
    dxgi
    dxguid
)

# Layer 2a: D3D11/DX12 RHI optimizations and FidelityFX DX12 interop bridge
add_library(ru_rhi STATIC
    src/display/Dx11RhiOpt.cpp
    src/display/FsrDx12Bridge.cpp
    src/display/FsrDx12Bridge.h
    src/display/UpscalerTypes.h
)
ru_configure_static_lib(ru_rhi)
target_link_libraries(ru_rhi PUBLIC
    ru_core
    ru_d3d11_util
)

# Layer 2b: Frostbite engine hooks, bootstrap, settings, and blueprint patching
add_library(ru_frostbite STATIC
    src/frostbite/Bootstrap.cpp
    src/frostbite/EnginePatches.cpp
    src/frostbite/EngineSettings.cpp
    src/frostbite/Math.cpp
    src/frostbite/BlueprintPatcher.cpp
    src/frostbite/EbxBuilder.cpp
    src/frostbite/CasBundleCacheFix.cpp
    src/frostbite/Lz4FastDecoder.cpp
    src/frostbite/Lz4FastDecoderAsm.asm
    src/frostbite/EnlightenFix.cpp
    src/frostbite/HavokPhysicsFix.cpp
    src/frostbite/JobSystemOpt.cpp
    src/frostbite/PathfindingFix.cpp
    src/frostbite/RendererParticleFix.cpp
    src/frostbite/ShaderSystemFix.cpp
    src/frostbite/StreamingPoolFix.cpp
    src/frostbite/TerrainVtFix.cpp
    src/frostbite/VegetationFix.cpp
)
ru_configure_static_lib(ru_frostbite)
target_link_libraries(ru_frostbite PUBLIC
    ru_core
    dxgi
    dxguid
)

# Layer 3: domain feature modules
add_library(ru_gameplay STATIC
    src/gameplay/DiscordIpcClient.cpp
    src/gameplay/DiscordRichPresence.cpp
    src/gameplay/EmpTargetingFix.cpp
    src/gameplay/EventSpawnerFix.cpp
    src/gameplay/IntroSkipFix.cpp
    src/gameplay/OnlineNetworkFix.cpp
    src/gameplay/VideoSlotFix.cpp
    src/gameplay/LoadingFix.cpp
    src/gameplay/SaveIntegrityFix.cpp
    src/gameplay/SinglePlayerPauseFix.cpp
)
ru_configure_static_lib(ru_gameplay)
target_link_libraries(ru_gameplay PUBLIC ru_core ru_frostbite)

add_library(ru_input STATIC
    src/input/ImpulseTriggerFix.cpp
    src/input/RawInputFix.cpp
)
ru_configure_static_lib(ru_input)
target_link_libraries(ru_input PUBLIC ru_core ru_frostbite)

add_library(ru_audio STATIC
    src/audio/EaAudioCoreFix.cpp
    src/audio/GinsuAudioFix.cpp
    src/audio/HeadphoneBinauralDsp.cpp
    src/audio/HeadphoneBinauralFix.cpp
)
ru_configure_static_lib(ru_audio)
target_link_libraries(ru_audio PUBLIC ru_core ru_frostbite)

add_library(ru_interpolation STATIC
    src/interpolation/VehicleInterpolation.cpp
    src/interpolation/HelicopterInterpolation.cpp
    src/interpolation/WheelAndFxInterpolation.cpp
    src/interpolation/DriverAndAeroInterpolation.cpp
    src/interpolation/CameraInterpolation.cpp
    src/interpolation/UiAndWorldInterpolation.cpp
    src/interpolation/WeaponInterpolation.cpp
)
ru_configure_static_lib(ru_interpolation)
target_link_libraries(ru_interpolation PUBLIC ru_core ru_frostbite)

# Layer 4a: windowing, swapchain hub, low-latency pacing, and HUD scaling
add_library(ru_window STATIC
    src/display/AntiLag2.cpp
    src/display/NvidiaReflex.cpp
    src/display/DisplayHub.cpp
    src/display/HudScalingFix.cpp
)
ru_configure_static_lib(ru_window)
target_link_libraries(ru_window PUBLIC ru_core ru_frostbite ru_rhi)

# Layer 4b: WorldRenderer pass graph and post-processing pipeline
add_library(ru_render STATIC
    src/display/ArOverlayFix.cpp
    src/display/AutoExposureFix.cpp
    src/display/DiaphragmDof.cpp
    src/display/DynamicEnvmapOpt.cpp
    src/display/JitterController.cpp
    src/display/MotionBlur.cpp
    src/display/MotionVectors.cpp
    src/display/MotionVectorsCapture.cpp
    src/display/MotionVectorsGpu.cpp
    src/display/MotionVectorsInternal.h
    src/display/MotionVectorsShaders.h
    src/display/OcclusionScaleFix.cpp
    src/display/PlanarReflectionOpt.cpp
    src/display/RenderPipeline.cpp
    src/display/RenderPipeline.h
    src/display/ResampleFix.cpp
    src/display/SamplerBiasFix.cpp
    src/display/ShadowCascadeCache.cpp
    src/display/SmaaT2xFix.cpp
    src/display/TemporalAa.cpp
    src/display/TemporalAa.h
    src/display/TiledLightsFix.cpp
    src/display/Tonemapper.cpp
    src/display/UnleashedShadows.cpp
    src/display/Upscaler.cpp
    src/display/Upscaler.h
    src/display/Vbao.cpp
)
ru_configure_static_lib(ru_render)
target_link_libraries(ru_render PUBLIC
    ru_core
    ru_frostbite
    ru_rhi
    ru_interpolation
)

# Layer 5: native UI menus and Photo Mode composition layers
add_library(ru_ui STATIC
    src/ui/ScaleformFix.cpp
    src/ui/SettingsMenuAudio.cpp
    src/ui/SettingsMenuBlueprints.cpp
    src/ui/SettingsMenuControls.cpp
    src/ui/SettingsMenuExtras.cpp
    src/ui/SettingsMenuLoc.cpp
    src/ui/SettingsMenuMod.cpp
)
ru_configure_static_lib(ru_ui)
target_link_libraries(ru_ui PUBLIC
    ru_core
    ru_frostbite
    ru_rhi
    ru_window
)

add_library(ru_photomode STATIC
    src/photomode/PhotoMode.cpp
    src/photomode/PhotoModeCamera.cpp
    src/photomode/PhotoModeCapture.cpp
    src/photomode/PhotoModeEffects.cpp
    src/photomode/PhotoModeLutLoader.cpp
    src/photomode/PhotoModeUi.cpp
    src/photomode/PhotoModeUiBuilder.cpp
    src/photomode/PhotoModeWorld.cpp
)
ru_configure_static_lib(ru_photomode)
target_link_libraries(ru_photomode PUBLIC
    ru_core
    ru_frostbite
    ru_render
    ru_gameplay
    ru_input
    ru_interpolation
)

# Minimal DirectInput8 proxy and ASI loader -> build/<Config>/dinput8.dll
add_library(dinput8 SHARED
    src/loader/AsiLoader.cpp
    src/loader/ProxyDInput8.def
    src/loader/Version.rc
)
target_include_directories(dinput8 PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)
target_compile_definitions(dinput8 PRIVATE
    RU_TARGET_ASI_LOADER=1
    UNICODE
    _UNICODE
)
target_link_libraries(dinput8 PRIVATE kernel32)
set_target_properties(dinput8 PROPERTIES
    PREFIX ""
    OUTPUT_NAME "dinput8"
    SUFFIX ".dll"
    RUNTIME_OUTPUT_DIRECTORY "${RU_STAGING_DIR}"
    ARCHIVE_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}"
    PDB_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}"
)

# Main mod plugin -> build/<Config>/Scripts/RivalsUnleashed.asi
add_library(rivals_unleashed_asi SHARED
    src/loader/DllMain.cpp
    src/loader/ProfilerBridge.cpp
    src/loader/Version.rc
)
target_compile_definitions(rivals_unleashed_asi PRIVATE RU_TARGET_ASI=1)
target_link_libraries(rivals_unleashed_asi PRIVATE
    ru_core
    ru_frostbite
    ru_rhi
    ru_window
    ru_render
    ru_audio
    ru_input
    ru_gameplay
    ru_interpolation
    ru_ui
    ru_photomode
)
set_target_properties(rivals_unleashed_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "RivalsUnleashed"
    SUFFIX ".asi"
    RUNTIME_OUTPUT_DIRECTORY "${RU_STAGING_DIR}/Scripts"
    ARCHIVE_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}"
    PDB_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}"
)

# Optional Tracy client for standalone profiler plugin
add_library(tracy_client STATIC EXCLUDE_FROM_ALL
    external/tracy/public/TracyClient.cpp
)
target_include_directories(tracy_client PUBLIC
    ${CMAKE_SOURCE_DIR}/external/tracy/public
)
target_compile_definitions(tracy_client PUBLIC
    TRACY_ENABLE
    TRACY_MANUAL_LIFETIME
    TRACY_DELAYED_INIT
    TRACY_ON_DEMAND
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)
target_link_libraries(tracy_client PUBLIC
    ws2_32
    dbghelp
    advapi32
    psapi
)
if(MSVC)
    target_compile_options(tracy_client PRIVATE /w /Zc:threadSafeInit)
    set_target_properties(tracy_client PROPERTIES
        STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>"
    )
endif()

# Standalone profiler plugin -> build/<Config>/Scripts/RivalsProfiler.asi
add_library(rivals_profiler_asi SHARED EXCLUDE_FROM_ALL
    src/profiler/ProfilerEntry.cpp
    src/profiler/BufferViewer.cpp
    src/profiler/HookProfiler.cpp
    src/profiler/ProfilerCore.cpp
    src/profiler/EngineProbes.cpp
    src/profiler/GpuProfiler.cpp
    src/profiler/HudOverlay.cpp
    src/loader/Version.rc
)
target_include_directories(rivals_profiler_asi PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_SOURCE_DIR}/external/safetyhook
    ${CMAKE_SOURCE_DIR}/external/tracy/public
)
target_compile_definitions(rivals_profiler_asi PRIVATE
    RU_TARGET_PROFILER=1
    RU_PROFILER_TARGET=1
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    UNICODE
    _UNICODE
)
target_link_libraries(rivals_profiler_asi PRIVATE
    ru_core_base
    ru_d3d11_util
    tracy_client
    safetyhook
    d3d11
    dxgi
    dxguid
    dbghelp
    psapi
    user32
    gdi32
    shell32
    ole32
)
set_target_properties(rivals_profiler_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "RivalsProfiler"
    SUFFIX ".asi"
    RUNTIME_OUTPUT_DIRECTORY "${RU_STAGING_DIR}/Scripts"
    ARCHIVE_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}"
    PDB_OUTPUT_DIRECTORY "${RU_INTERMEDIATES_DIR}"
)

# Enforce target-to-target #include boundaries on every build.
add_custom_target(ru_check_layers
    COMMAND ${CMAKE_COMMAND}
        "-DSRC_DIR=${CMAKE_SOURCE_DIR}/src"
        "-DCMAKE_FILE=${CMAKE_SOURCE_DIR}/CMakeLists.txt"
        -P "${CMAKE_SOURCE_DIR}/cmake/CheckLayerBoundaries.cmake"
    COMMENT "Checking CMake layer #include boundaries"
)
add_dependencies(rivals_unleashed_asi ru_check_layers)
add_dependencies(rivals_profiler_asi ru_check_layers)

# Top-level target 1 (default): shipping layout in build/<Config>/
add_custom_target(rivals_unleashed ALL
    DEPENDS dinput8 rivals_unleashed_asi
    COMMAND ${CMAKE_COMMAND} -E make_directory "${RU_STAGING_DIR}/Scripts"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${RU_STAGING_DIR}/Licenses"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_BINARY_DIR}/generated/ReadMe.txt"
        "${RU_STAGING_DIR}/ReadMe.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/config/RivalsUnleashed.ini"
        "${RU_STAGING_DIR}/Scripts/RivalsUnleashed.ini"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/packaging/Licenses"
        "${RU_STAGING_DIR}/Licenses"
    COMMENT "Staging Rivals Unleashed layout in ${RU_STAGING_DIR}"
)

# Top-level target 2 (opt-in): shipping layout + Scripts/RivalsProfiler.asi + Tracy license
add_custom_target(profiler
    DEPENDS rivals_unleashed rivals_profiler_asi
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/external/tracy/LICENSE"
        "${RU_STAGING_DIR}/Licenses/Tracy-BSD-3-Clause.txt"
    COMMENT "Staging RivalsProfiler.asi and Tracy license in ${RU_STAGING_DIR}"
)
