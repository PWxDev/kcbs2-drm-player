cmake_minimum_required(VERSION 3.16)
project(kcbs2-drm-player LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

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

target_include_directories(kcbs2-drm-player PRIVATE
    src
)
target_compile_options(kcbs2-drm-player PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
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
    target_link_libraries(kcbs2-drm-player PRIVATE ws2_32 comdlg32)
endif()
