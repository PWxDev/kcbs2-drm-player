cmake_minimum_required(VERSION 3.16)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(KCBS2_THIRD_PARTY ${CMAKE_CURRENT_SOURCE_DIR}/../third_party)

if(NOT TARGET fdk-aac)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    add_subdirectory(${KCBS2_THIRD_PARTY}/fdk-aac ${CMAKE_CURRENT_BINARY_DIR}/fdk-aac EXCLUDE_FROM_ALL)
endif()

file(GLOB_RECURSE DRM_FDK_HEADERS ${KCBS2_THIRD_PARTY}/fdk-aac/*/include/*.h)
foreach(header IN LISTS DRM_FDK_HEADERS)
    get_filename_component(name ${header} NAME)
    configure_file(${header} ${CMAKE_CURRENT_BINARY_DIR}/include/fdk-aac/${name} COPYONLY)
endforeach()

include(${KCBS2_THIRD_PARTY}/dream/sources.cmake)

file(GLOB EVS_COM_SOURCES CONFIGURE_DEPENDS ${KCBS2_THIRD_PARTY}/evs/lib_com/*.c)
file(GLOB EVS_DEC_SOURCES CONFIGURE_DEPENDS ${KCBS2_THIRD_PARTY}/evs/lib_dec/*.c)
add_library(kcbs2_evs_dec STATIC
    ${EVS_COM_SOURCES}
    ${EVS_DEC_SOURCES}
    ${KCBS2_THIRD_PARTY}/evs/lib_enc/ACcontextMapping_enc.c
    ${KCBS2_THIRD_PARTY}/evs/lib_enc/ari_enc.c
)
target_include_directories(kcbs2_evs_dec PUBLIC
    ${KCBS2_THIRD_PARTY}/evs/lib_com
    ${KCBS2_THIRD_PARTY}/evs/lib_dec
    ${KCBS2_THIRD_PARTY}/evs/lib_enc
)
target_compile_definitions(kcbs2_evs_dec PRIVATE
    exp2x_tab_long=evs_exp2x_tab_long
    exp2w_tab_long=evs_exp2w_tab_long
    exp2_tab_long=evs_exp2_tab_long
)
target_compile_options(kcbs2_evs_dec PRIVATE -O2 -w)
if(CMAKE_C_COMPILER_ID MATCHES "^(AppleClang|Clang|GNU)$")
    target_compile_options(kcbs2_evs_dec PRIVATE -ffp-contract=off)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DRM_FFTW REQUIRED IMPORTED_TARGET fftw3)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

add_library(kcbs2_drm_core STATIC
    ${DREAM_SOURCES}
    ${KCBS2_THIRD_PARTY}/speexdsp/libspeexdsp/resample.c
    engine.cpp
    dprk_evs.cpp
    dprk_acelp_rt.cpp
    dprk_tcx_rt.cpp
    dprk_hq_rt.cpp
    dprk_text_keys.cpp
)

if(NOT APPLE AND NOT WIN32)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/include/speexdsp_config_types.h
        "#ifndef KCBS2_SPEEXDSP_CONFIG_TYPES_H\n#define KCBS2_SPEEXDSP_CONFIG_TYPES_H\n#include <stdint.h>\ntypedef int16_t spx_int16_t;\ntypedef uint16_t spx_uint16_t;\ntypedef int32_t spx_int32_t;\ntypedef uint32_t spx_uint32_t;\n#endif\n")
endif()

target_include_directories(kcbs2_drm_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${KCBS2_THIRD_PARTY}/dream
    ${KCBS2_THIRD_PARTY}/dream/src
    ${KCBS2_THIRD_PARTY}/speexdsp/include
    ${CMAKE_CURRENT_BINARY_DIR}/include
)
target_compile_definitions(kcbs2_drm_core PRIVATE
    SDRPP_DRM_SPEEX_RESAMPLE
    HAVE_LIBFDK_AAC
    HAVE_USAC
    HAVE_LIBZ
    HAVE_STDINT_H
    FLOATING_POINT
    EXPORT=
    KCBS2_DREAM_NO_SOUND
    EXECUTABLE_NAME=\"kcbs2-drm-player\"
)
if(WIN32)
    target_compile_definitions(kcbs2_drm_core PRIVATE WIN32_LEAN_AND_MEAN)
endif()
target_compile_options(kcbs2_drm_core PRIVATE -O2 -Wno-deprecated-declarations -Wno-write-strings)
target_link_libraries(kcbs2_drm_core PUBLIC
    fdk-aac
    kcbs2_evs_dec
    PkgConfig::DRM_FFTW
    ZLIB::ZLIB
    Threads::Threads
)
if(WIN32)
    target_link_libraries(kcbs2_drm_core PUBLIC ws2_32 winmm)
endif()
