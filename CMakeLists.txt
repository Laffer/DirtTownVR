cmake_minimum_required(VERSION 3.20)
project(dirttown_vr CXX C)

set(CMAKE_CXX_STANDARD 17)
if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>)
endif()

include(FetchContent)

# SDL3 is used twice: its headers/procs list define the jump-table layout for the shim, and its shared build becomes
# SDL3_real.dll (the real implementation). It must be >= the SDL version inside dirttown.exe (newer is fine).
FetchContent_Declare(SDL3
  GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
  GIT_TAG        release-3.4.0
  GIT_SHALLOW    TRUE)
set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)

# OpenXR loader (static, linked into vrprobe.dll)
FetchContent_Declare(OpenXR
  GIT_REPOSITORY https://github.com/KhronosGroup/OpenXR-SDK.git
  GIT_TAG        release-1.1.63
  GIT_SHALLOW    TRUE)
set(DYNAMIC_LOADER OFF CACHE BOOL "" FORCE)
set(BUILD_API_LAYERS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_CONFORMANCE_TESTS OFF CACHE BOOL "" FORCE)

# OpenVR (optional second backend, vrprobe.ini backend_openvr=1): header + import lib are used to build, openvr_api.dll ships next to vrprobe.dll
FetchContent_Declare(OpenVR
  GIT_REPOSITORY https://github.com/ValveSoftware/openvr.git
  GIT_TAG        v2.15.6
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  _no_cmake_here)  # only the headers / import lib / dll are used, not its CMake project

# MinHook (BSD 2-clause): hooks the game's renderer (src/gamecam, v1.0.14). Built here from its sources, not its CMake project.
FetchContent_Declare(MinHook
  GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
  GIT_TAG        v1.3.4
  GIT_SHALLOW    TRUE
  SOURCE_SUBDIR  _no_cmake_here)

FetchContent_MakeAvailable(SDL3 OpenXR OpenVR MinHook)

# Expose the raw D3D12 device / queue / texture resource from SDL3_real.dll (idempotent source patch).
set(SDL3_SRC "${sdl3_SOURCE_DIR}")
# Appends three exported helpers to SDL's D3D12 backend so the shim can reach the raw D3D12 device, queue and
# texture resource behind SDL_GPU objects (idempotent; built into SDL3_real.dll).
set(_sdl_d3d12 "${sdl3_SOURCE_DIR}/src/gpu/d3d12/SDL_gpu_d3d12.c")
file(READ "${_sdl_d3d12}" _sdl_d3d12_content)
string(FIND "${_sdl_d3d12_content}" "dirttown-vr v3" _sdl_patch_pos)
if(_sdl_patch_pos EQUAL -1)
  # drop an older (v1 / v2) patch block if present, then append the current one
  string(FIND "${_sdl_d3d12_content}" "#ifdef SDL_GPU_D3D12\n// ---- dirttown-vr" _old_pos)
  if(NOT _old_pos EQUAL -1)
    string(SUBSTRING "${_sdl_d3d12_content}" 0 ${_old_pos} _sdl_d3d12_content)
    file(WRITE "${_sdl_d3d12}" "${_sdl_d3d12_content}")
  endif()
  file(APPEND "${_sdl_d3d12}" "

#ifdef SDL_GPU_D3D12
// ---- dirttown-vr v3: raw handles for the OpenXR bridge, shading-rate (foveation) hooks ----
__declspec(dllexport) void *SDLVR_D3D12_GetDevice(SDL_GPUDevice *device)
{
    return device ? (void *)((D3D12Renderer *)device->driverData)->device : NULL;
}
__declspec(dllexport) void *SDLVR_D3D12_GetQueue(SDL_GPUDevice *device)
{
    return device ? (void *)((D3D12Renderer *)device->driverData)->commandQueue : NULL;
}
__declspec(dllexport) void *SDLVR_D3D12_GetTextureResource(SDL_GPUTexture *texture)
{
    D3D12TextureContainer *c = (D3D12TextureContainer *)texture;
    return (c && c->activeTexture) ? (void *)c->activeTexture->resource : NULL;
}
static const IID SDLVR_IID_CmdList5 = { 0x55050859, 0x4024, 0x474c, { 0x87, 0xf5, 0x64, 0x72, 0xea, 0xee, 0x44, 0xea } };
/* Fixed foveation: apply (or clear, image == NULL) a screen-space shading-rate image on a command buffer. 1 = done. */
__declspec(dllexport) int SDLVR_D3D12_SetShadingRateImage(SDL_GPUCommandBuffer *commandBuffer, void *image)
{
    D3D12CommandBuffer *cb = (D3D12CommandBuffer *)commandBuffer;
    ID3D12GraphicsCommandList5 *l5 = NULL;
    D3D12_SHADING_RATE_COMBINER comb[2];
    if (!cb || !cb->graphicsCommandList) return 0;
    if (FAILED(ID3D12GraphicsCommandList_QueryInterface(cb->graphicsCommandList, &SDLVR_IID_CmdList5, (void **)&l5)) || !l5) return 0;
    comb[0] = D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
    comb[1] = image ? D3D12_SHADING_RATE_COMBINER_OVERRIDE : D3D12_SHADING_RATE_COMBINER_PASSTHROUGH;
    ID3D12GraphicsCommandList5_RSSetShadingRate(l5, D3D12_SHADING_RATE_1X1, comb);
    ID3D12GraphicsCommandList5_RSSetShadingRateImage(l5, (ID3D12Resource *)image);
    ID3D12GraphicsCommandList5_Release(l5);
    return 1;
}
#endif
")
  message(STATUS "dirttown-vr: patched SDL_gpu_d3d12.c")
else()
  message(STATUS "dirttown-vr: SDL_gpu_d3d12.c already patched")
endif()

# Find the shim sources wherever they are under this folder (src/, source/, flat, ...), ignoring build output.
file(GLOB_RECURSE _vrxr_hits "${CMAKE_CURRENT_SOURCE_DIR}/vrxr.cpp")
list(FILTER _vrxr_hits EXCLUDE REGEX "/(build|_deps|out)/")
if(NOT _vrxr_hits)
  file(GLOB _top RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/*")
  file(GLOB _sub RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/*/*")
  list(FILTER _sub EXCLUDE REGEX "^(build|out)/")
  message(FATAL_ERROR
    "vrxr.cpp not found under: ${CMAKE_CURRENT_SOURCE_DIR}\n"
    "Top level: ${_top}\n"
    "One level down: ${_sub}\n"
    "(file names must be exactly vrprobe.cpp, vrxr.cpp, vrxr.h - Windows may hide a .txt extension)")
endif()
list(GET _vrxr_hits 0 _vrxr_path)
get_filename_component(VR_SRC_DIR "${_vrxr_path}" DIRECTORY)
foreach(_f vrprobe.cpp vrxr.h)
  if(NOT EXISTS "${VR_SRC_DIR}/${_f}")
    message(FATAL_ERROR "${_f} is missing next to vrxr.cpp (${VR_SRC_DIR}). Copy all three files into the same folder.")
  endif()
endforeach()
message(STATUS "dirttown-vr: sources in ${VR_SRC_DIR}")

set_target_properties(SDL3-shared PROPERTIES OUTPUT_NAME "SDL3_real")
# Release layout: only "DirtTown vr launcher.exe" and CHANGELOG.md in the root folder; vrprobe.dll, SDL3_real.dll, openvr_api.dll and simhub\ go into mod\
set_target_properties(SDL3-shared PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/mod")

# v1.0.14 camera hook (src/gamecam, by Patrick Veilleux): detour_thunks.asm needs MASM (ml64, part of Visual Studio)
enable_language(ASM_MASM)
add_library(minhook STATIC
  "${minhook_SOURCE_DIR}/src/buffer.c" "${minhook_SOURCE_DIR}/src/hook.c"
  "${minhook_SOURCE_DIR}/src/trampoline.c" "${minhook_SOURCE_DIR}/src/hde/hde64.c")
target_include_directories(minhook PUBLIC "${minhook_SOURCE_DIR}/include")
add_library(dtvr_gamecam STATIC
  "${VR_SRC_DIR}/gamecam/gamecam.cpp" "${VR_SRC_DIR}/gamecam/call_chain.cpp" "${VR_SRC_DIR}/gamecam/detours.cpp"
  "${VR_SRC_DIR}/gamecam/camera_swap.cpp" "${VR_SRC_DIR}/gamecam/detour_thunks.asm")
target_include_directories(dtvr_gamecam PUBLIC "${VR_SRC_DIR}/gamecam")
target_link_libraries(dtvr_gamecam PRIVATE minhook)
# v1.0.18: the game's machine data as it loads (src/gamedata, by Patrick Veilleux): driver seats are held still
add_library(dtvr_gamedata STATIC "${VR_SRC_DIR}/gamedata/seat_travel.cpp" "${VR_SRC_DIR}/gamedata/mirror_list.cpp" "${VR_SRC_DIR}/gamedata/mirror_code.cpp"
            "${VR_SRC_DIR}/gamedata/machine_name.cpp" "${VR_SRC_DIR}/gamedata/machine_code.cpp")
target_include_directories(dtvr_gamedata PUBLIC "${VR_SRC_DIR}/gamedata")
target_link_libraries(dtvr_gamedata PRIVATE minhook)
set_target_properties(dtvr_gamecam dtvr_gamedata minhook PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
# its tests: cmake --build build --config Release --target gamecam_tests, then build\tests\Release\gamecam_tests.exe
add_executable(gamecam_tests EXCLUDE_FROM_ALL tests/test_main.cpp tests/gamecam_test.cpp tests/gamecam_hook_test.cpp tests/gamedata_test.cpp tests/vrmath_test.cpp tests/i18n_test.cpp tests/cab_motion_test.cpp tests/ride_view_test.cpp tests/outline_test.cpp tests/redact_test.cpp tests/rear_cam_test.cpp tests/mirror_list_test.cpp tests/transfer_sizes_test.cpp tests/air_test.cpp tests/vehicles_test.cpp tests/box_stack_test.cpp)
target_compile_definitions(gamecam_tests PRIVATE LANG_DIR=L"${CMAKE_CURRENT_SOURCE_DIR}/lang")
target_include_directories(gamecam_tests PRIVATE "${VR_SRC_DIR}" ${sdl3_SOURCE_DIR}/include)
target_link_libraries(gamecam_tests PRIVATE dtvr_gamecam dtvr_gamedata minhook)
set_target_properties(gamecam_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")

add_library(vrprobe SHARED "${VR_SRC_DIR}/vrprobe.cpp" "${VR_SRC_DIR}/vrxr.cpp" "${VR_SRC_DIR}/music.cpp")
target_include_directories(vrprobe PRIVATE
  ${sdl3_SOURCE_DIR}/include
  ${sdl3_SOURCE_DIR}/src
  ${sdl3_SOURCE_DIR}/src/dynapi)
target_include_directories(vrprobe PRIVATE ${openvr_SOURCE_DIR}/headers)
target_link_libraries(vrprobe PRIVATE dtvr_gamecam dtvr_gamedata openxr_loader gdiplus ws2_32 pdh "${openvr_SOURCE_DIR}/lib/win64/openvr_api.lib")
# v0.9.99 music player: Media Foundation (decoding), XAudio2 (output), WinHTTP (radio), property store (tags)
target_link_libraries(vrprobe PRIVATE mfplat mfreadwrite mfuuid xaudio2 winhttp propsys ole32 shell32 shlwapi)
if(MSVC)
  # openvr_api.dll is loaded on demand: the mod still starts (OpenXR) when the file is missing
  target_link_libraries(vrprobe PRIVATE delayimp)
  target_link_options(vrprobe PRIVATE /DELAYLOAD:openvr_api.dll)
  # Windows "N" editions have no Media Foundation without the Media Feature Pack: load it on first use so the mod still starts
  target_link_options(vrprobe PRIVATE /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll /DELAYLOAD:xaudio2_9.dll /DELAYLOAD:winhttp.dll /DELAYLOAD:propsys.dll)
endif()
set_target_properties(vrprobe PROPERTIES PREFIX "" RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/$<CONFIG>/mod")
# The shim never links SDL; it only borrows headers. Keep both DLLs side by side.
add_dependencies(vrprobe SDL3-shared)
add_custom_command(TARGET vrprobe POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy "${openvr_SOURCE_DIR}/bin/win64/openvr_api.dll" $<TARGET_FILE_DIR:vrprobe>)
# MinHook's licence goes with the binary it is linked into
add_custom_command(TARGET vrprobe POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy "${minhook_SOURCE_DIR}/LICENSE.txt" "$<TARGET_FILE_DIR:vrprobe>/MinHook-LICENSE.txt")
# SimHub definition + icon, next to vrprobe.dll (the shim registers simhub/Dirt Town.simdef with SimHub at game start)
add_custom_command(TARGET vrprobe POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/simhub" "$<TARGET_FILE_DIR:vrprobe>/simhub")
# External language files (lang/*.ini), next to vrprobe.dll (and copied to the game folder by the launcher)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/lang")
  add_custom_command(TARGET vrprobe POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/lang" "$<TARGET_FILE_DIR:vrprobe>/lang")
endif()

# v1.1.1: release signing tool (not shipped): dtsign genkey / sign / verify, see tools/dtsign.cpp and src/relsig.h
# draws the clouds and the water without the game: air_preview <camera block> <out.ppm>
add_executable(air_preview EXCLUDE_FROM_ALL tools/air_preview.cpp)
target_link_libraries(air_preview PRIVATE SDL3::SDL3)
set_target_properties(air_preview PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
# compares shaders/tree.hlsl with the game's tree shaders: tree_check <game folder>\shaders
add_executable(tree_check EXCLUDE_FROM_ALL tools/tree_check.cpp)
target_link_libraries(tree_check PRIVATE SDL3::SDL3)
set_target_properties(tree_check PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
add_executable(dtsign EXCLUDE_FROM_ALL tools/dtsign.cpp)
target_include_directories(dtsign PRIVATE "${VR_SRC_DIR}")
target_link_libraries(dtsign PRIVATE bcrypt crypt32)

# Launcher / setup program ("DirtTown vr launcher.exe"): finds the game, installs the mod files, edits key bindings, starts the game.
if(EXISTS "${VR_SRC_DIR}/launcher.cpp")
  add_executable(DirtTownVR WIN32 "${VR_SRC_DIR}/launcher.cpp" "${VR_SRC_DIR}/launcher.rc")  # launcher.rc: the exe / window icon (launcher.ico)
  set_target_properties(DirtTownVR PROPERTIES OUTPUT_NAME "DirtTown vr launcher")
  target_link_libraries(DirtTownVR PRIVATE gdiplus ole32 shell32 shlwapi advapi32 user32 gdi32 winhttp bcrypt)
  # the launcher's UPDATE LOG window reads CHANGELOG.md from its own folder
  add_custom_command(TARGET DirtTownVR POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/CHANGELOG.md" $<TARGET_FILE_DIR:DirtTownVR>)
  # v0.10.3: the flat edition ("DirtTown SimHub FFB.exe"): the same launcher source for players without a headset (SimHub and force feedback)
  add_executable(DirtTownFlat WIN32 "${VR_SRC_DIR}/launcher.cpp" "${VR_SRC_DIR}/launcher.rc")
  set_target_properties(DirtTownFlat PROPERTIES OUTPUT_NAME "DirtTown SimHub FFB")
  target_compile_definitions(DirtTownFlat PRIVATE DT_FLAT=1)
  target_link_libraries(DirtTownFlat PRIVATE gdiplus ole32 shell32 shlwapi advapi32 user32 gdi32 winhttp bcrypt)
  # draws every tab of both launchers in every language to PNG files and clicks through them, without showing a window (tools/launcher_shots.cpp)
  foreach(kind vr flat)
    add_executable(launcher_shots_${kind} EXCLUDE_FROM_ALL tools/launcher_shots.cpp)
    target_include_directories(launcher_shots_${kind} PRIVATE "${VR_SRC_DIR}")
    target_link_libraries(launcher_shots_${kind} PRIVATE gdiplus ole32 shell32 shlwapi advapi32 user32 gdi32 winhttp bcrypt)
    set_target_properties(launcher_shots_${kind} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests")
  endforeach()
  target_compile_definitions(launcher_shots_flat PRIVATE DT_FLAT=1)
endif()
