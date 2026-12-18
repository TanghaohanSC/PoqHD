# PoqHD's ddraw.dll for 秦殇 (POQ.exe, 32 bit).
#
# Needs llvm-mingw (https://github.com/mstorsjo/llvm-mingw), CMake and Ninja on PATH:
#
#   cmake --preset release && cmake --build --preset release     build/release/ddraw.dll
#   cmake --preset dev && cmake --build --preset dev             build/dev/ddraw.dll (never released)
cmake_minimum_required(VERSION 3.28)
project(PoqHD VERSION 1.3 LANGUAGES C CXX)      # (C: MinHook)

option(POQHD_DEV "Development build: the game's own drawing carried out too, as a reference; its pictures saved" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- libraries, each at a fixed version, downloaded at the first configure ----

include(FetchContent)
set(FETCHCONTENT_BASE_DIR "${PROJECT_SOURCE_DIR}/build/_deps")

# (SOURCE_SUBDIR none: only its files are used, not its own build)
FetchContent_Declare(openal_soft                # sound
    URL https://github.com/kcat/openal-soft/releases/download/1.25.2/openal-soft-1.25.2-bin.zip
    URL_HASH SHA256=67a0c4b800bd860c93c04f38caf8cbe4875f9c84700ac430efc451f70e265434
    SOURCE_SUBDIR none)
FetchContent_Declare(dr_libs                    # WAV files (0.14.6)
    URL https://github.com/mackron/dr_libs/archive/35b5c392cc15456736c440a68dbe073178bbffe0.zip
    URL_HASH SHA256=043e8df3b6b80c96d024e1bc2abfafbd28119eb4d669e841de679f9d3965f04f
    SOURCE_SUBDIR none)
FetchContent_Declare(lodepng                    # PNG files (20261207)
    URL https://github.com/lvandeve/lodepng/archive/95678a980e3f3d5633fa4a58a8d3e7b3854d64ee.zip
    URL_HASH SHA256=cf85de74c69600952a2b1e1302768dd2ba96a76c3663a54b94548c404149f143
    SOURCE_SUBDIR none)
FetchContent_Declare(stb_image_resize           # pictures made smaller (2.51)
    URL https://github.com/nothings/stb_image_resize/archive/a4f303e34a92d1410d510cbe85a1781ce4b8c9fd.zip
    URL_HASH SHA256=dab31ffec0eb9520ae10a2e2987e69b414be29327f682f5804cfd1d2a2c37bbc
    SOURCE_SUBDIR none)
FetchContent_Declare(wil                        # COM pointers, handles
    URL https://github.com/microsoft/wil/archive/refs/tags/v1.0.260126.7.zip
    URL_HASH SHA256=134981a466e92d39bdd184b939c9e6f5089c66da1a809af15ad1b159af1a993f
    SOURCE_SUBDIR none)
FetchContent_Declare(minhook                    # functions of the game hooked
    URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.4.zip
    URL_HASH SHA256=172708123daa0c98d20d3a980b16a50be14af243dc95dee6f79c24193ad010e4
    EXCLUDE_FROM_ALL)
FetchContent_Declare(nlohmann_json              # the game's list of picture libraries, a JSON file (3.12.0)
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/include.zip
    URL_HASH SHA256=b8cb0ef2dd7f57f18933997c9934bb1fa962594f701cd5a8d3c2c80541559372
    SOURCE_SUBDIR none)
set(CMAKE_POLICY_VERSION_MINIMUM 3.10)          # (MinHook asks for an older one)
FetchContent_MakeAvailable(openal_soft dr_libs lodepng stb_image_resize wil minhook nlohmann_json)

# the libraries that are a file or two, compiled as they are
add_library(third_party STATIC src/third_party.cpp "${lodepng_SOURCE_DIR}/lodepng.cpp")
target_include_directories(third_party SYSTEM PUBLIC
    "${openal_soft_SOURCE_DIR}/include" "${dr_libs_SOURCE_DIR}" "${lodepng_SOURCE_DIR}" "${stb_image_resize_SOURCE_DIR}" "${wil_SOURCE_DIR}/include"
    "${nlohmann_json_SOURCE_DIR}/single_include")
target_compile_options(third_party PRIVATE -w)
set_target_properties(third_party PROPERTIES CXX_EXTENSIONS ON)         # (dr_wav takes wide file names only with them)

# PoqHD\soft_oal.dll, imported on the first call
set(OPENAL_IMPORT "${PROJECT_BINARY_DIR}/libsoft_oal.a")
add_custom_command(OUTPUT "${OPENAL_IMPORT}"
    COMMAND "${CMAKE_DLLTOOL}" -m i386 -D soft_oal.dll -d "${openal_soft_SOURCE_DIR}/libs/Win32/OpenAL32.def" -l "${OPENAL_IMPORT}"
    VERBATIM)
add_custom_target(openal_import DEPENDS "${OPENAL_IMPORT}")

# ---- the shaders, compiled now: the DLL carries their bytecode (gpu_shaders.h) ----

add_executable(hlslc tools/hlslc.cpp)
target_compile_options(hlslc PRIVATE -Wall)
target_link_libraries(hlslc PRIVATE d3dcompiler_47)
target_link_options(hlslc PRIVATE -static)

set(SHADERS "${PROJECT_BINARY_DIR}/generated/gpu_shaders.h")
add_custom_command(OUTPUT "${SHADERS}"
    COMMAND hlslc "${PROJECT_SOURCE_DIR}/src/draw/gpu/gpu.hlsl" "${SHADERS}"
        vs_draw:vs_4_0 vs_rects:vs_4_0 vs_particle:vs_4_0
        ps_solid:ps_4_0 ps_draw:ps_4_0 ps_draw_one:ps_4_0 ps_draw_four:ps_4_0 ps_dim:ps_4_0 ps_tint:ps_4_0
        ps_glyph:ps_4_0 ps_video:ps_4_0 ps_particle:ps_4_0
    DEPENDS hlslc src/draw/gpu/gpu.hlsl
    VERBATIM)
file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/generated")

# ---- ddraw.dll ----

add_library(ddraw SHARED exports.def "${SHADERS}"
    src/base/config.cpp
    src/base/files.cpp
    src/base/image.cpp
    src/base/log.cpp
    src/base/patch.cpp
    src/base/text.cpp
    src/ddraw/ddraw.cpp
    src/draw/follow.cpp
    src/draw/font.cpp
    src/draw/gfx3d.cpp
    src/draw/gpu/buffers.cpp
    src/draw/gpu/device.cpp
    src/draw/gpu/paint.cpp
    src/draw/gpu/plan.cpp
    src/draw/gpu/render.cpp
    src/draw/gpu/textures.cpp
    src/draw/gpu/type.cpp
    src/draw/light.cpp
    src/draw/pictures.cpp
    src/draw/stream.cpp
    src/draw/text.cpp
    src/draw/ui.cpp
    src/draw/xbm.cpp
    src/game/address_space.cpp
    src/game/camera.cpp
    src/game/files.cpp
    src/game/game.cpp
    src/game/gbk.cpp
    src/game/library.cpp
    src/game/menus.cpp
    src/game/multiplayer.cpp
    src/game/pacing.cpp
    src/game/resolution.cpp
    src/game/engine.cpp
    src/game/scenes.cpp
    src/game/scripts.cpp
    src/game/texts.cpp
    src/game/settings.cpp
    src/game/tables.cpp
    src/game/thumbs.cpp
    src/game/typing.cpp
    src/game/weather.cpp
    src/main.cpp
    src/sound/effects.cpp
    src/sound/engine.cpp
    src/sound/game.cpp
    src/sound/mfx.cpp
    src/sound/streaming.cpp
    src/video/player.cpp
    src/video/video.cpp
    src/window/hooks.cpp
    src/window/window.cpp)
if(POQHD_DEV)
    target_sources(ddraw PRIVATE
        src/dev/console.cpp
        src/dev/dev.cpp
        src/draw/check.cpp
        src/draw/gpu/measure.cpp)
endif()
set_target_properties(ddraw PROPERTIES PREFIX "")
target_include_directories(ddraw PRIVATE src "${PROJECT_BINARY_DIR}/generated")
# Windows 10 and later, as Steam
target_compile_definitions(ddraw PRIVATE _WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN
    POQHD_VERSION="${PROJECT_VERSION}" $<$<BOOL:${POQHD_DEV}>:POQHD_DEV>)

# no destructor runs at exit: releasing Direct3D under the loader lock, the other threads gone, can hang it
target_compile_options(ddraw PRIVATE -Wall -Wno-unknown-pragmas
    -fno-exceptions -fno-rtti -fno-c++-static-destructors)

add_dependencies(ddraw openal_import)
target_link_libraries(ddraw PRIVATE third_party minhook "${OPENAL_IMPORT}" delayimp
    d3d11 dwrite dxgi gdi32 imm32 mfplat mfreadwrite mfuuid ole32 synchronization uuid winmm)
target_link_options(ddraw PRIVATE -static -Wl,--enable-stdcall-fixup
    -Wl,--delayload=soft_oal.dll -Wl,--delayload=mfplat.dll -Wl,--delayload=mfreadwrite.dll)

if(POQHD_DEV)
    # where the ddraw+offsets in the log are
    target_link_options(ddraw PRIVATE "-Wl,-Map=${PROJECT_BINARY_DIR}/ddraw.map")
else()
    target_link_options(ddraw PRIVATE -s)
endif()

# ---- what goes into the game's folder: cmake --install build/release --prefix <folder> ----

install(TARGETS ddraw RUNTIME DESTINATION .)
install(FILES "${openal_soft_SOURCE_DIR}/bin/Win32/soft_oal.dll" DESTINATION PoqHD)
