set(GUEST "${NG2}/generated/default")
include("${GUEST}/sources.cmake")
include("${NG2}/packaging/switch/guest_cards.cmake")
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

file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../VERSION" NG2_NX_VERSION LIMIT_COUNT 1)
# A pre-package comparison must hash the same pending version as the NRO.
if(DEFINED ENV{NG2_NX_PENDING_VERSION})
    set(NG2_NX_VERSION "$ENV{NG2_NX_PENDING_VERSION}")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../sources.cmake")
set(PLUME_VULKAN_HEADERS "${NG2}/thirdparty/rexglue-sdk/thirdparty/vulkan-headers/include")
add_subdirectory("${NG2}/thirdparty/plume" plume EXCLUDE_FROM_ALL)
# Upload chunks carry both index data and the late draw arguments. Build
# this one file in the smoke tree with the matching Vulkan usage flag.
# The PC renderer and its submodule remain untouched.
set(vk_source "${NG2}/thirdparty/plume/plume_vulkan.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${vk_source}")
file(READ "${vk_source}" vk_original)
string(REPLACE "? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : 0;"
    "? (VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) : 0;"
    vk_smoke "${vk_original}")
if(vk_original STREQUAL vk_smoke)
    message(FATAL_ERROR "Plume Vulkan index buffer usage changed")
endif()
# The 24-byte static layout uses two raw integer UV words. The PC
# Vulkan fork otherwise falls through to VK_FORMAT_UNDEFINED in Release.
# Mirror deko3d's DkVtxAttribSize_2x32 / Uint for the isolated test.
if(NOT vk_smoke MATCHES "case RenderFormat::R32G32_UINT:")
    string(REPLACE "case RenderFormat::R32G32_FLOAT:"
        "case RenderFormat::R32G32_UINT:\n            return VK_FORMAT_R32G32_UINT;\n        case RenderFormat::R32G32_FLOAT:"
        vk_smoke "${vk_smoke}")
endif()
foreach(packed R32G32_UINT R32G32B32_UINT R32G32B32A32_UINT)
    if(NOT vk_smoke MATCHES "case RenderFormat::${packed}:[ \t\r\n]*return VK_FORMAT_${packed};")
        message(FATAL_ERROR "Missing Vulkan integer vertex format ${packed}")
    endif()
endforeach()
set(vk_generated "${CMAKE_CURRENT_BINARY_DIR}/plume_vulkan_nx.cpp")
file(WRITE "${vk_generated}.in" "${vk_smoke}")
configure_file("${vk_generated}.in" "${vk_generated}" COPYONLY)
set_source_files_properties("${vk_source}" TARGET_DIRECTORY plume PROPERTIES HEADER_FILE_ONLY TRUE)
target_sources(plume PRIVATE "${vk_generated}")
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
            "${NG2}/src/gpu/shaders/float7e3.hlsli"
            "${CMAKE_CURRENT_LIST_DIR}/test-shaders.sh" "${NG2}/cmake/embed_spirv.cmake"
    VERBATIM)

set(INSTANCES "${SHADER_DIR}/ng2_instance_programs.cpp")
file(GLOB NG2_VARIANT_INPUTS CONFIGURE_DEPENDS "${NG2}/out/nx/shaders/hlsl/*_vs.hlsl"
     "${NG2}/out/nx/shaders/hlsl/*_ps.hlsl")
add_custom_command(OUTPUT "${INSTANCES}"
    COMMAND python3 "${CMAKE_CURRENT_LIST_DIR}/instance_shaders.py" "${INSTANCES}"
    DEPENDS "${CMAKE_CURRENT_LIST_DIR}/instance_shaders.py" "${CMAKE_CURRENT_LIST_DIR}/../shaders.py"
            ${NG2_VARIANT_INPUTS}
    VERBATIM)
add_executable(ng2_smoke ../main.cpp ../platform.cpp indirect.cpp "${CMAKE_CURRENT_BINARY_DIR}/camera_records.cpp" "${INSTANCES}"
    ${NG2_FILES} "${NG2}/src/gpu/kernel_waits.cpp" "${SMOLV}/smolv.cpp" ${SHADERS})
target_include_directories(ng2_smoke PRIVATE "${NG2}" "${GUEST}" "${NG2}/src" "${NG2}/src/gpu" "${SMOLV}")
target_link_libraries(ng2_smoke PRIVATE ng2_test_ppc rex::runtime plume zstd)
target_compile_options(ng2_smoke PRIVATE -ffp-contract=off -fno-strict-aliasing)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${NG2}/packaging/switch/VERSION")
target_compile_definitions(ng2_smoke PRIVATE NG2_NX_SMOKE=1)
rexglue_configure_target(ng2_smoke)
set_source_files_properties(../main.cpp "${REXGLUE_SHARE_DIR}/rex_app.cpp" PROPERTIES
    INCLUDE_DIRECTORIES "${NG2}/thirdparty/rexglue-sdk/thirdparty/imgui")
set_target_properties(ng2_smoke PROPERTIES BUILD_WITH_INSTALL_RPATH OFF)
