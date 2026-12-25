# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20)

project(RivalsUnleashed VERSION 1.5.1 LANGUAGES C CXX)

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

if(NOT WIN32)
    message(FATAL_ERROR "RivalsUnleashed only supports Windows.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "RivalsUnleashed requires an x64 (64-bit) Windows target.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(
        /W4
        /EHsc
        /MP
        /Zc:threadSafeInit-
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:Release>:/Gy>
        $<$<CONFIG:Release>:/Gw>
        $<$<CONFIG:Release>:/GL>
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

# Common library
add_library(ru_common STATIC
    src/core/Callbacks.cpp
    src/core/Config.cpp
    src/core/Logger.cpp
    src/core/Memory.cpp
    src/core/RuntimeState.cpp
    src/core/HangDebugger.cpp
    src/core/HookTransaction.cpp
    src/core/SehMemory.cpp
    src/frostbite/Bootstrap.cpp
    src/frostbite/EnginePatches.cpp
    src/frostbite/EngineSettings.cpp
    src/frostbite/Math.cpp
    src/frostbite/BlueprintPatcher.cpp
    src/frostbite/EbxBuilder.cpp
    src/frostbite/CasBundleCacheFix.cpp
    src/frostbite/EnlightenFix.cpp
    src/frostbite/HavokPhysicsFix.cpp
    src/frostbite/JobSystemOpt.cpp
    src/frostbite/PathfindingFix.cpp
    src/frostbite/RendererParticleFix.cpp
    src/frostbite/ShaderSystemFix.cpp
    src/frostbite/StreamingPoolFix.cpp
    src/frostbite/TerrainVtFix.cpp
    src/frostbite/VegetationFix.cpp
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
    src/input/ImpulseTriggerFix.cpp
    src/input/RawInputFix.cpp
    src/audio/EaAudioCoreFix.cpp
    src/audio/GinsuAudioFix.cpp
    src/audio/HeadphoneBinauralDsp.cpp
    src/audio/HeadphoneBinauralFix.cpp
    src/interpolation/VehicleInterpolation.cpp
    src/interpolation/HelicopterInterpolation.cpp
    src/interpolation/WheelAndFxInterpolation.cpp
    src/interpolation/DriverAndAeroInterpolation.cpp
    src/interpolation/CameraInterpolation.cpp
    src/interpolation/UiAndWorldInterpolation.cpp
    src/interpolation/WeaponInterpolation.cpp
    src/display/AntiLag2.cpp
    src/display/NvidiaReflex.cpp
    src/display/ArOverlayFix.cpp
    src/display/AutoExposureFix.cpp
    src/display/D3d11Helpers.cpp
    src/display/DisplayHub.cpp
    src/display/Dx11RhiOpt.cpp
    src/display/DiaphragmDof.cpp
    src/display/DynamicEnvmapOpt.cpp
    src/display/HudScalingFix.cpp
    src/display/JitterController.cpp
    src/display/MotionVectors.cpp
    src/display/OcclusionScaleFix.cpp
    src/display/PlanarReflectionOpt.cpp
    src/display/ResampleFix.cpp
    src/display/SamplerBiasFix.cpp
    src/display/ShadowCascadeCache.cpp
    src/display/SmaaT2xFix.cpp
    src/display/TiledLightsFix.cpp
    src/display/Tonemapper.cpp
    src/display/UnleashedShadows.cpp
    src/display/Vbao.cpp
    src/photomode/PhotoMode.cpp
    src/photomode/PhotoModeCamera.cpp
    src/photomode/PhotoModeCapture.cpp
    src/photomode/PhotoModeEffects.cpp
    src/photomode/PhotoModeLutLoader.cpp
    src/photomode/PhotoModeUi.cpp
    src/photomode/PhotoModeUiBuilder.cpp
    src/photomode/PhotoModeWorld.cpp
    src/ui/ScaleformFix.cpp
    src/ui/SettingsMenuBlueprints.cpp
    src/ui/SettingsMenuLoc.cpp
    src/ui/SettingsMenuMod.cpp
)
target_include_directories(ru_common PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_SOURCE_DIR}/external/safetyhook
)
target_compile_definitions(ru_common PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    UNICODE
    _UNICODE
)
target_link_libraries(ru_common PUBLIC
    user32
    gdi32
    shell32
    ole32
    dxgi
    dxguid
    safetyhook
)
if(MSVC)
    set_target_properties(ru_common PROPERTIES
        STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>"
    )
endif()

# Target 1: dinput8.dll proxy
add_library(rivals_dinput8 SHARED
    src/loader/DllMain.cpp
    src/loader/ProxyDInput8.cpp
    src/loader/ProxyDInput8.def
    src/loader/Version.rc
)
target_compile_definitions(rivals_dinput8 PRIVATE RU_PROXY_DINPUT8=1)
set_target_properties(rivals_dinput8 PROPERTIES
    PREFIX ""
    OUTPUT_NAME "dinput8"
    SUFFIX ".dll"
)
target_link_libraries(rivals_dinput8 PRIVATE ru_common)

# Target 2: RivalsUnleashed.asi plugin
add_library(rivals_asi SHARED
    src/loader/DllMain.cpp
    src/loader/Version.rc
)
target_compile_definitions(rivals_asi PRIVATE RU_TARGET_ASI=1)
set_target_properties(rivals_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "RivalsUnleashed"
    SUFFIX ".asi"
)
target_link_libraries(rivals_asi PRIVATE ru_common)

# Optional profiler targets (excluded from default builds; zero impact on shipping binaries).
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

add_library(ru_profiler STATIC EXCLUDE_FROM_ALL
    src/profiler/HookProfiler.cpp
    src/profiler/ProfilerCore.cpp
    src/profiler/EngineProbes.cpp
    src/profiler/GpuProfiler.cpp
    src/profiler/HudOverlay.cpp
)
target_include_directories(ru_profiler PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
    ${CMAKE_SOURCE_DIR}/external/safetyhook
    ${CMAKE_SOURCE_DIR}/external/tracy/public
)
target_compile_definitions(ru_profiler PUBLIC
    RU_PROFILER_TARGET=1
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    UNICODE
    _UNICODE
)
target_link_libraries(ru_profiler PUBLIC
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
if(MSVC)
    set_target_properties(ru_profiler PROPERTIES
        STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>"
    )
endif()

add_library(rivals_dinput8_profile SHARED EXCLUDE_FROM_ALL
    src/loader/DllMain.cpp
    src/loader/ProxyDInput8.cpp
    src/loader/ProxyDInput8.def
    src/loader/Version.rc
    src/profiler/BufferViewer.cpp
    src/profiler/ProfilerEntry.cpp
)
target_compile_definitions(rivals_dinput8_profile PRIVATE
    RU_PROXY_DINPUT8=1
    RU_PROFILER_TARGET=1
)
set_target_properties(rivals_dinput8_profile PROPERTIES
    PREFIX ""
    OUTPUT_NAME "dinput8"
    SUFFIX ".dll"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler"
    PDB_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler"
)
target_link_libraries(rivals_dinput8_profile PRIVATE
    ru_common
    ru_profiler
)

add_library(rivals_asi_profile SHARED EXCLUDE_FROM_ALL
    src/loader/DllMain.cpp
    src/loader/Version.rc
    src/profiler/BufferViewer.cpp
    src/profiler/ProfilerEntry.cpp
)
target_compile_definitions(rivals_asi_profile PRIVATE
    RU_TARGET_ASI=1
    RU_PROFILER_TARGET=1
)
set_target_properties(rivals_asi_profile PROPERTIES
    PREFIX ""
    OUTPUT_NAME "RivalsUnleashed"
    SUFFIX ".asi"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler"
    PDB_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler"
)
target_link_libraries(rivals_asi_profile PRIVATE
    ru_common
    ru_profiler
)

set(RU_PROFILER_VANILLA_CORE_SOURCES
    src/profiler/VanillaEntry.cpp
    src/loader/Version.rc
    src/core/Callbacks.cpp
    src/core/Logger.cpp
    src/core/Memory.cpp
    src/core/SehMemory.cpp
    src/core/HookTransaction.cpp
    src/core/RuntimeState.cpp
    src/display/D3d11Helpers.cpp
)

add_library(rivals_profiler_vanilla SHARED EXCLUDE_FROM_ALL
    ${RU_PROFILER_VANILLA_CORE_SOURCES}
    src/loader/ProxyDInput8.cpp
    src/loader/ProxyDInput8.def
)
target_compile_definitions(rivals_profiler_vanilla PRIVATE
    RU_PROXY_DINPUT8=1
    RU_PROFILER_TARGET=1
    RU_PROFILER_VANILLA=1
)
set_target_properties(rivals_profiler_vanilla PROPERTIES
    PREFIX ""
    OUTPUT_NAME "dinput8"
    SUFFIX ".dll"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler/vanilla"
    PDB_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler/vanilla"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler/vanilla"
)
target_link_libraries(rivals_profiler_vanilla PRIVATE
    ru_profiler
    safetyhook
    d3d11
    dxgi
    dxguid
    user32
    gdi32
    shell32
    ole32
)

add_library(rivals_profiler_vanilla_asi SHARED EXCLUDE_FROM_ALL
    ${RU_PROFILER_VANILLA_CORE_SOURCES}
)
target_compile_definitions(rivals_profiler_vanilla_asi PRIVATE
    RU_TARGET_ASI=1
    RU_PROFILER_TARGET=1
    RU_PROFILER_VANILLA=1
)
set_target_properties(rivals_profiler_vanilla_asi PROPERTIES
    PREFIX ""
    OUTPUT_NAME "RivalsUnleashed"
    SUFFIX ".asi"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler/vanilla"
    PDB_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler/vanilla"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/profiler/vanilla"
)
target_link_libraries(rivals_profiler_vanilla_asi PRIVATE
    ru_profiler
    safetyhook
    d3d11
    dxgi
    dxguid
    user32
    gdi32
    shell32
    ole32
)
