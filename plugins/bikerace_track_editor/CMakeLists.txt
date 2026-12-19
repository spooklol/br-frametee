cmake_minimum_required(VERSION 3.10)
project(bikerace_track_editor_plugin C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED TRUE)

set(HOST_APP_DIR "" CACHE PATH "Path to the FrameTee project root")
if(NOT HOST_APP_DIR)
    message(FATAL_ERROR "Please provide the path to the host application root via -DHOST_APP_DIR=../..")
endif()

add_library(${PROJECT_NAME} SHARED track_editor.c)

set_source_files_properties(track_editor.c PROPERTIES
    COMPILE_DEFINITIONS CIMGUI_DEFINE_ENUMS_AND_STRUCTS
)

# games/bikerace for br_sim.h: the plugin reads the open level's br_track (it links none of the module).
target_include_directories(${PROJECT_NAME} PRIVATE
    "${HOST_APP_DIR}/include"
    "${HOST_APP_DIR}/src/plugins"
    "${HOST_APP_DIR}/libs/cglm/include"
    "${HOST_APP_DIR}/libs/cimgui"
    "${HOST_APP_DIR}/libs/cimgui/imgui"
    "${HOST_APP_DIR}/games/bikerace"
)

if(NOT MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
    target_link_libraries(${PROJECT_NAME} PRIVATE m)
endif()

set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME bikerace_track_editor)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    install(TARGETS ${PROJECT_NAME}
        RUNTIME DESTINATION "${HOST_APP_DIR}/build/plugins"
        LIBRARY DESTINATION "${HOST_APP_DIR}/build/plugins"
    )
endif()

if(WIN32)
    if(TARGET frametee)
        target_link_libraries(${PROJECT_NAME} PRIVATE frametee)
    elseif(EXISTS "${HOST_APP_DIR}/build/libframetee.dll.a")
        target_link_libraries(${PROJECT_NAME} PRIVATE "${HOST_APP_DIR}/build/libframetee.dll.a")
        set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "")
    else()
        target_link_libraries(${PROJECT_NAME} PRIVATE
            "${HOST_APP_DIR}/build/$<IF:$<BOOL:${CMAKE_CONFIGURATION_TYPES}>,$<CONFIG>,${CMAKE_BUILD_TYPE}>/frametee.lib"
        )
    endif()
endif()
