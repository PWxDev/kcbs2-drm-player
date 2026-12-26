cmake_minimum_required(VERSION 3.16)
project(kcbs2-drm-player LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Git QUIET)
set(KCBS2_GIT_DESCRIBE "dev")
set(KCBS2_GIT_SHA "unknown")
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" describe --tags --always --dirty
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _kcbs2_git_desc
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(_kcbs2_git_desc)
        set(KCBS2_GIT_DESCRIBE "${_kcbs2_git_desc}")
    endif()
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _kcbs2_git_sha
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(_kcbs2_git_sha)
        set(KCBS2_GIT_SHA "${_kcbs2_git_sha}")
    endif()
endif()
set(KCBS2_BUILD_NUMBER "")
if(DEFINED ENV{GITHUB_RUN_NUMBER} AND NOT "$ENV{GITHUB_RUN_NUMBER}" STREQUAL "")
    set(KCBS2_BUILD_NUMBER "$ENV{GITHUB_RUN_NUMBER}")
endif()
set(KCBS2_VERSION_DISPLAY "${KCBS2_GIT_DESCRIBE}")
if(NOT KCBS2_GIT_SHA STREQUAL "unknown")
    string(FIND "${KCBS2_VERSION_DISPLAY}" "${KCBS2_GIT_SHA}" _kcbs2_sha_idx)
    if(_kcbs2_sha_idx EQUAL -1)
        set(KCBS2_VERSION_DISPLAY "${KCBS2_VERSION_DISPLAY} (${KCBS2_GIT_SHA})")
    endif()
endif()
if(NOT KCBS2_BUILD_NUMBER STREQUAL "")
    set(KCBS2_VERSION_DISPLAY "${KCBS2_VERSION_DISPLAY} build #${KCBS2_BUILD_NUMBER}")
endif()

add_subdirectory(core)

find_package(PkgConfig REQUIRED)
find_package(OpenGL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(GLFW3 REQUIRED IMPORTED_TARGET glfw3)
pkg_check_modules(PORTAUDIO REQUIRED IMPORTED_TARGET portaudio-2.0)
pkg_check_modules(FFTW3F REQUIRED IMPORTED_TARGET fftw3f)

# Dear ImGui v1.87 + GLFW / OpenGL3 backends
add_library(kcbs2_imgui STATIC
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/imgui_impl_glfw.cpp
    third_party/imgui/imgui_impl_opengl3.cpp
)
target_include_directories(kcbs2_imgui PUBLIC
    third_party/imgui
)
target_link_libraries(kcbs2_imgui PUBLIC
    PkgConfig::GLFW3
    OpenGL::GL
)

add_executable(kcbs2-drm-player
    src/main.cpp
    src/ui_app.cpp
    src/player_controller.cpp
    src/dsp_ddc.cpp
    src/fft_waterfall.cpp
    src/audio_out.cpp
    src/sources/iq_source.cpp
    src/sources/file_source.cpp
    src/sources/rtlsdr_source.cpp
    src/sources/uhd_source.cpp
    src/sources/airspyhf_source.cpp
    src/sources/hackrf_source.cpp
    src/sources/net_iq_source.cpp
)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/version_info.h"
"#pragma once
#define KCBS2_VERSION_DISPLAY \"${KCBS2_VERSION_DISPLAY}\"
#define KCBS2_GIT_DESCRIBE \"${KCBS2_GIT_DESCRIBE}\"
#define KCBS2_GIT_SHA \"${KCBS2_GIT_SHA}\"
#define KCBS2_BUILD_NUMBER \"${KCBS2_BUILD_NUMBER}\"
"
)

target_include_directories(kcbs2-drm-player PRIVATE
    src
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_compile_options(kcbs2-drm-player PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-O2;-Wall;-Wextra;-Wno-unused-parameter>")
target_link_libraries(kcbs2-drm-player PRIVATE
    kcbs2_drm_core
    kcbs2_imgui
    OpenGL::GL
    PkgConfig::GLFW3
    PkgConfig::PORTAUDIO
    PkgConfig::FFTW3F
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    ${CMAKE_DL_LIBS}
)
if(WIN32)
    enable_language(RC)
    set(KCBS2_WIN_VERSION "0,0,0,0")
    if(KCBS2_GIT_DESCRIBE MATCHES "^v([0-9]+)[.]([0-9]+)[.]([0-9]+)")
        set(KCBS2_WIN_VERSION "${CMAKE_MATCH_1},${CMAKE_MATCH_2},${CMAKE_MATCH_3},0")
    endif()
    configure_file(src/windows.rc.in generated/windows.rc @ONLY)
    target_sources(kcbs2-drm-player PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated/windows.rc")
    target_link_libraries(kcbs2-drm-player PRIVATE ws2_32 comdlg32 shell32)
endif()

option(KCBS2_INPUT_TESTS "Enable file and loopback transport regression tests" OFF)
if(KCBS2_INPUT_TESTS)
    enable_testing()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_executable(input_probe tests/input_probe.cpp src/audio_out.cpp
        src/sources/net_iq_source.cpp src/sources/file_source.cpp)
    target_include_directories(input_probe PRIVATE src)
    target_link_libraries(input_probe PRIVATE PkgConfig::PORTAUDIO OpenSSL::SSL
        OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})
    if(WIN32)
        target_link_libraries(input_probe PRIVATE ws2_32)
    endif()
    add_test(NAME list_backends COMMAND kcbs2-drm-player --list-backends)
    set_tests_properties(list_backends PROPERTIES TIMEOUT 30)
    foreach(suite files network tls)
        add_test(NAME input_${suite} COMMAND Python3::Interpreter
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/inputs.py" $<TARGET_FILE:input_probe> ${suite})
        set_tests_properties(input_${suite} PROPERTIES TIMEOUT 40)
    endforeach()
endif()
