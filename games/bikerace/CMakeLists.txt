# Bike Race game module (C).
#
# Physics lives in br_sim.c and is independent of FrameTee; bikerace_game.c is
# the ABI glue. Tracks are not part of the module: users generate them from
# their own installed copy of the game (see README.md).

cmake_minimum_required(VERSION 3.14)

option(FRAMETEE_BUILD_BIKERACE "Build the Bike Race game module" ON)
if(NOT FRAMETEE_BUILD_BIKERACE)
    return()
endif()

add_library(bikerace_game MODULE
    bikerace_game.c
    br_sim.c
    br_import.c
    br_ucl.c
    br_replay.c
)

set_target_properties(bikerace_game PROPERTIES
    PREFIX ""
    OUTPUT_NAME "bikerace"
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_VISIBILITY_PRESET hidden
)

target_include_directories(bikerace_game PRIVATE
    ${FRAMETEE_ABI_INCLUDE_DIR}
    ${CMAKE_SOURCE_DIR}/libs/cimgui
    ${CMAKE_SOURCE_DIR}/libs/stb
)

target_compile_definitions(bikerace_game PRIVATE CIMGUI_DEFINE_ENUMS_AND_STRUCTS)

# UCLs (user created levels) are downloaded from a level server.
find_package(CURL REQUIRED)
target_link_libraries(bikerace_game PRIVATE CURL::libcurl)

# WebP is the format Bike Race uses for its full bike sprites. Reuse FrameTee's
# FFmpeg dependency to decode those user-imported images when graphics are live.
if(TARGET PkgConfig::FRAMETEE_VIDEO_FFMPEG)
    target_link_libraries(bikerace_game PRIVATE PkgConfig::FRAMETEE_VIDEO_FFMPEG)
    target_compile_definitions(bikerace_game PRIVATE BR_HAS_FFMPEG=1)
endif()

# Bit-exact float behaviour: no fused multiply-add contraction, no fast-math,
# no x87 excess precision.
if(NOT MSVC)
    target_compile_options(bikerace_game PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -ffp-contract=off -fno-fast-math -fexcess-precision=standard)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86|AMD64|amd64")
        target_compile_options(bikerace_game PRIVATE -msse2 -mfpmath=sse)
    endif()
    target_link_libraries(bikerace_game PRIVATE m)
else()
    target_compile_options(bikerace_game PRIVATE /fp:strict)
endif()

# The start screen calls into the editor's ImGui; on Windows those symbols have
# to be resolved at link time against the host executable's import library.
if(WIN32 AND TARGET frametee)
    target_link_libraries(bikerace_game PRIVATE frametee)
endif()

# Headless check of the physics against a track file (no FrameTee needed).
add_executable(bikerace_simcheck tools/simcheck.c br_sim.c)
set_target_properties(bikerace_simcheck PROPERTIES C_STANDARD 11)
if(NOT MSVC)
    target_compile_options(bikerace_simcheck PRIVATE -ffp-contract=off -fno-fast-math -fexcess-precision=standard)
    target_link_libraries(bikerace_simcheck PRIVATE m)
endif()

# Headless check of the APK track import (no FrameTee needed).
add_executable(bikerace_importcheck tools/importcheck.c br_import.c)
set_target_properties(bikerace_importcheck PROPERTIES C_STANDARD 11)
target_include_directories(bikerace_importcheck PRIVATE ${CMAKE_SOURCE_DIR}/libs/stb)
if(NOT MSVC)
    target_compile_options(bikerace_importcheck PRIVATE -ffp-contract=off -fno-fast-math -fexcess-precision=standard)
    target_link_libraries(bikerace_importcheck PRIVATE m)
endif()
