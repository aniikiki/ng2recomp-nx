cmake_minimum_required(VERSION 3.25)
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/VERSION" NG2_NX_VERSION LIMIT_COUNT 1)
if(DEFINED ENV{NG2_NX_PENDING_VERSION})
    set(NG2_NX_VERSION "$ENV{NG2_NX_PENDING_VERSION}")
endif()
project(ng2_nx VERSION "${NG2_NX_VERSION}" LANGUAGES C CXX ASM)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/VERSION")
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_EXTENSIONS OFF)
get_filename_component(NG2 "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(NX_ROOT "${NG2}/out/nx")
set(LAZARUS "${NX_ROOT}/ref/Lazarus")
set(SDK "${LAZARUS}/sdk")
set(PLUME "${LAZARUS}/app/thirdparty/plume")
set(REXGLUE_SWITCH_NO_NVK ON CACHE BOOL "" FORCE)
add_subdirectory("${SDK}" sdk EXCLUDE_FROM_ALL)
add_subdirectory("${LAZARUS}/app/thirdparty/uam" uam EXCLUDE_FROM_ALL)
add_library(ng2_deko STATIC "${PLUME}/plume_deko3d.cpp" "${PLUME}/plume_deko3d_commands.cpp")
target_include_directories(ng2_deko PUBLIC "${PLUME}" PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(ng2_deko PUBLIC PLUME_PLATFORM_SWITCH=1)
target_link_libraries(ng2_deko PRIVATE uamlib deko3d nx)

set(GUEST "${NG2}/generated/default")
if(EXISTS "${GUEST}/sources.cmake")
    include("${GUEST}/sources.cmake")
    include("${NG2}/packaging/switch/guest_cards.cmake")
    add_library(ng2_ppc OBJECT ${GENERATED_SOURCES})
    target_precompile_headers(ng2_ppc PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/ppc.h")
    target_compile_options(ng2_ppc PRIVATE -O1 -g0 -ffp-contract=off -fno-strict-aliasing
                           -fno-math-errno -fno-trapping-math -fmax-errors=5)
    target_include_directories(ng2_ppc PRIVATE "${NG2}" "${GUEST}" "${SDK}/switch_compat")
    target_link_libraries(ng2_ppc PRIVATE rex::runtime)
endif()

if(TARGET ng2_ppc)
    include(sources.cmake)
    # Allow GCC to vectorize variable-length index swaps with a scalar tail.
    set_property(SOURCE "${NG2}/src/gpu/video.cpp" "${NG2}/src/gpu/video_draw_worker.cpp"
        APPEND PROPERTY COMPILE_OPTIONS -fvect-cost-model=dynamic)
    add_executable(ng2-startup main.cpp platform.cpp "${CMAKE_CURRENT_BINARY_DIR}/camera_records.cpp" ${NG2_FILES}
        "${NX_ROOT}/shaders/ng2_cache.cpp" "${NX_ROOT}/shaders/ng2_cache.S")
    target_include_directories(ng2-startup PRIVATE "${NG2}" "${GUEST}" "${NG2}/src" "${NG2}/src/gpu"
        "${SDK}/switch_compat" "${SDK}/thirdparty/xxHash")
    target_link_libraries(ng2-startup PRIVATE ng2_ppc ng2_deko)
    # libnx gives new pthreads the complete launcher mask before threadStart.
    # Restrict ordinary NG2 threads even when launched with all four cores.
    target_link_options(ng2-startup PRIVATE "LINKER:--wrap=svcSetThreadCoreMask")
    target_compile_options(ng2-startup PRIVATE -ffp-contract=off -fno-strict-aliasing -fmax-errors=24)
    rexglue_switch_configure_target(ng2-startup)
    rexglue_switch_add_nro(ng2-startup
        NAME "NG2 Recompiled" AUTHOR "aniikiki" VERSION "${PROJECT_VERSION}"
        ICON "${CMAKE_CURRENT_SOURCE_DIR}/ng2.jpg")
endif()
