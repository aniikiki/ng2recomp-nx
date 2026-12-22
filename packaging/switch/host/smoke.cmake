set(GUEST "${NG2}/generated/default")
include("${GUEST}/sources.cmake")
# Clang on AArch64 takes several minutes on the generated 48k-call
# straight-line block. Keep every registration in order in a static array.
set(registration "${GUEST}/ng2_register.cpp")
list(REMOVE_ITEM GENERATED_SOURCES "${registration}")
list(APPEND GENERATED_SOURCES "${CMAKE_CURRENT_BINARY_DIR}/register_table.cpp")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/register_table.cpp"
    COMMAND python3 "${CMAKE_CURRENT_LIST_DIR}/register_table.py" "${registration}"
            "${CMAKE_CURRENT_BINARY_DIR}/register_table.cpp"
    DEPENDS "${registration}" "${CMAKE_CURRENT_LIST_DIR}/register_table.py" VERBATIM)
add_library(ng2_test_ppc OBJECT ${GENERATED_SOURCES})
target_link_libraries(ng2_test_ppc PRIVATE rex::runtime)
target_precompile_headers(ng2_test_ppc PRIVATE "${GUEST}/ng2_pch.h")
target_include_directories(ng2_test_ppc PRIVATE "${NG2}" "${NG2}/src" "${GUEST}")
target_compile_options(ng2_test_ppc PRIVATE -g0 -ffp-contract=off -fno-strict-aliasing)
rexglue_apply_target_settings(ng2_test_ppc)

include("${CMAKE_CURRENT_LIST_DIR}/../sources.cmake")
set(PLUME_VULKAN_HEADERS "${NG2}/thirdparty/rexglue-sdk/thirdparty/vulkan-headers/include")
add_subdirectory("${NG2}/thirdparty/plume" plume EXCLUDE_FROM_ALL)
find_package(X11 REQUIRED)
target_link_libraries(plume PUBLIC X11::X11)

set(SMOLV "${NG2}/thirdparty/XenosRecomp/thirdparty/smol-v/source")
set(SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
set(SHADERS "${SHADER_DIR}/ng2_shader_cache.cpp")
file(GLOB INTERNAL "${NG2}/src/gpu/shaders/*.hlsl")
foreach(hlsl IN LISTS INTERNAL)
    get_filename_component(name "${hlsl}" NAME_WE)
    list(APPEND SHADERS "${SHADER_DIR}/${name}.cpp")
endforeach()
file(GLOB RECOMPILER "${NG2}/thirdparty/XenosRecomp/XenosRecomp/*.cpp"
                      "${NG2}/thirdparty/XenosRecomp/XenosRecomp/*.h")
add_custom_command(OUTPUT ${SHADERS}
    COMMAND bash "${CMAKE_CURRENT_LIST_DIR}/test-shaders.sh"
    DEPENDS "${NG2}/out/nx/shaders/default.img" ${INTERNAL} ${RECOMPILER}
            "${CMAKE_CURRENT_LIST_DIR}/test-shaders.sh" "${NG2}/cmake/embed_spirv.cmake"
    VERBATIM)

add_executable(ng2_smoke ../main.cpp ../platform.cpp "${CMAKE_CURRENT_BINARY_DIR}/camera_records.cpp"
    ${NG2_FILES} "${NG2}/src/gpu/kernel_waits.cpp" "${SMOLV}/smolv.cpp" ${SHADERS})
target_include_directories(ng2_smoke PRIVATE "${NG2}" "${GUEST}" "${NG2}/src" "${NG2}/src/gpu" "${SMOLV}")
target_link_libraries(ng2_smoke PRIVATE ng2_test_ppc rex::runtime plume zstd)
target_compile_options(ng2_smoke PRIVATE -ffp-contract=off -fno-strict-aliasing)
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../VERSION" NG2_NX_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/../VERSION")
target_compile_definitions(ng2_smoke PRIVATE NG2_NX_SMOKE=1 NG2_VERSION="${NG2_NX_VERSION}")
rexglue_configure_target(ng2_smoke)
set_source_files_properties(../main.cpp "${REXGLUE_SHARE_DIR}/rex_app.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${NG2}/thirdparty/rexglue-sdk/thirdparty/imgui")
set_target_properties(ng2_smoke PROPERTIES BUILD_WITH_INSTALL_RPATH OFF)
