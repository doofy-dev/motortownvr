cmake_minimum_required(VERSION 3.20)
project(MotorTownVR LANGUAGES CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Build for 64-bit Windows. On Linux use -DCMAKE_TOOLCHAIN_FILE=cmake/mingw64.cmake.")
endif()

find_path(OPENXR_HEADERS NAMES openxr.h PATH_SUFFIXES openxr
    HINTS /usr/include/openxr REQUIRED)
set(MOTORTOWN_VR_OPENXR_LOADER "" CACHE FILEPATH "Optional path to the Khronos Win64 openxr_loader.dll")
option(MOTORTOWN_VR_DIAGNOSTICS "Build stereo pixel sampling and draw tracing for troubleshooting" OFF)

add_executable(MotorTownVR main.cpp src/game_build.cpp)
add_library(MotorTownXR SHARED src/mod.cpp src/game_build.cpp src/openxr.cpp src/stereo_blit.cpp
    src/stereo_output.cpp src/world_ui.cpp src/mirror_window.cpp)
if(MOTORTOWN_VR_DIAGNOSTICS)
    target_sources(MotorTownXR PRIVATE src/stereo_diagnostics.cpp)
    target_compile_definitions(MotorTownXR PRIVATE MOTORTOWN_VR_DIAGNOSTICS)
endif()
target_link_libraries(MotorTownXR PRIVATE d3d11 d3dcompiler dxgi dxguid user32)
target_include_directories(MotorTownXR PRIVATE "${OPENXR_HEADERS}")
set_target_properties(MotorTownXR PROPERTIES PREFIX "")

foreach(target MotorTownVR MotorTownXR)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    if(MINGW)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++)
        if(NOT MOTORTOWN_VR_DIAGNOSTICS)
            target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:-s>")
        endif()
    endif()
endforeach()

if(MINGW)
    target_link_options(MotorTownVR PRIVATE -municode)
endif()

add_custom_command(TARGET MotorTownVR POST_BUILD
    COMMAND ${CMAKE_COMMAND} "-Ddestination=$<TARGET_FILE_DIR:MotorTownVR>" -P
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/seed-settings.cmake" VERBATIM)

if(MOTORTOWN_VR_OPENXR_LOADER)
    if(NOT EXISTS "${MOTORTOWN_VR_OPENXR_LOADER}")
        message(FATAL_ERROR "MOTORTOWN_VR_OPENXR_LOADER does not exist.")
    endif()
    add_custom_command(TARGET MotorTownXR POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${MOTORTOWN_VR_OPENXR_LOADER}"
        "$<TARGET_FILE_DIR:MotorTownXR>/openxr_loader.dll" VERBATIM)
endif()
