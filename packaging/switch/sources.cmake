# The NRO and the Linux smoke test run these same game hooks.
include("${CMAKE_CURRENT_LIST_DIR}/mission_reads.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/async_reads.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/dlc_headers.cmake")
set(NG2_CAMERA_RECORDS "${NG2}/mods-builtin/master-edition/camera.bin")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${NG2_CAMERA_RECORDS}")
file(READ "${NG2_CAMERA_RECORDS}" NG2_CAMERA_HEX HEX)
file(SIZE "${NG2_CAMERA_RECORDS}" NG2_CAMERA_SIZE)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," NG2_CAMERA_HEX "${NG2_CAMERA_HEX}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/camera_records.cpp.in"
    "#include <cstdint>\nextern const uint8_t kCameraRecords[] = {${NG2_CAMERA_HEX}};\n"
    "extern const uint32_t kCameraRecordsSize = ${NG2_CAMERA_SIZE};\n")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/camera_records.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/camera_records.cpp" COPYONLY)
set(NG2_FILES
    gpu/video.cpp gpu/video_draw_worker.cpp gpu/native_gpu.cpp gpu/d3d_hooks.cpp
    gpu/win_display.cpp gpu/menu_label.cpp gpu/prompts.cpp
    high_fps/high_fps.cpp high_fps/input_120hz.cpp high_fps/camera_120hz.cpp high_fps/state_bridge.cpp
    base_resolution.cpp aspect.cpp frame_wait.cpp storage_prompt.cpp game_fixes.cpp gameplay.cpp menu_mouse.cpp
    extras.cpp mods.cpp camera.cpp cheats.cpp screen_shake.cpp dlc.cpp perf_overlay.cpp rebind.cpp)
list(TRANSFORM NG2_FILES PREPEND "${NG2}/src/")
list(APPEND NG2_FILES "${NG2}/packaging/switch/settings.cpp" "${NG2}/packaging/switch/tu3_kernels.cpp")

# Only the boot message and in-game overlay consume the version string.
set_property(SOURCE "${NG2}/packaging/switch/main.cpp" "${NG2}/src/perf_overlay.cpp"
    APPEND PROPERTY COMPILE_DEFINITIONS NG2_VERSION="${NG2_NX_VERSION}")

# Hash the effective package version. VERSION is written only after
# verification, so a build in progress may have a newer number.
set(probe "${NG2}/packaging/switch/calibration.cpp")
list(APPEND NG2_FILES "${probe}")
file(GLOB_RECURSE probe_headers CONFIGURE_DEPENDS "${NG2}/src/*.h" "${NG2}/src/*.hpp"
     "${NG2}/src/gpu/shaders/*.hlsl" "${NG2}/packaging/switch/*.h")
file(GLOB probe_scripts CONFIGURE_DEPENDS "${NG2}/packaging/switch/*.patch" "${NG2}/packaging/switch/*.cmake")
set(probe_inputs "${io_pc}" "${io_script}" ${NG2_FILES} ${probe_headers} ${probe_scripts} "${NG2}/packaging/switch/main.cpp"
    "${NG2}/packaging/switch/platform.cpp" "${NG2}/packaging/switch/CMakeLists.txt"
    "${NG2}/packaging/switch/host/smoke.cmake" "${NG2}/packaging/switch/host/instance_shaders.py"
    "${NG2}/packaging/switch/host/indirect.cpp"
    "${NG2}/packaging/switch/ppc_cards.py" "${NG2}/packaging/switch/native_stores.py"
    "${NG2}/packaging/switch/visibility.py" "${NG2}/packaging/switch/tu3_jobs.py"
    "${NG2}/packaging/switch/tu3_render.py" "${NG2}/packaging/switch/tu3_instances.py"
    "${NG2}/packaging/switch/tu3_lighting.py" "${NG2}/packaging/switch/tu3_bounds.py"
    "${NG2}/packaging/switch/tu3_effects.py"
    "${NG2}/packaging/switch/tu3_angles.py"
    "${NG2}/packaging/switch/tu3_stages.py"
    "${NG2}/packaging/switch/tu3_material.py" "${NG2}/packaging/switch/tu3_states.py"
    "${NG2}/packaging/switch/native_vmx.py" "${NG2}/packaging/switch/shaders.py" "${NG2}/packaging/switch/cache.py"
    "${NG2}/packaging/ng2-pipelines-seed.bin")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${probe_inputs})
set(probe_hashes "version=${NG2_NX_VERSION}\n")
foreach(input IN LISTS probe_inputs)
    file(SHA256 "${input}" digest)
    string(APPEND probe_hashes "${digest}")
endforeach()
string(SHA256 probe_id "${probe_hashes}")
string(SUBSTRING "${probe_id}" 0 16 probe_id)
set_property(SOURCE "${probe}" APPEND PROPERTY COMPILE_DEFINITIONS NG2_PERF_ID="${probe_id}")

# The desktop package installs this file next to its executable. Embed the
# same key list in the NRO and the Docker executable for clean SD installs.
set(seed "${NG2}/packaging/ng2-pipelines-seed.bin")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${seed}")
file(READ "${seed}" seed_data HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," seed_data "${seed_data}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/pipeline_seed.cpp.in"
    "#include <cstdint>\nextern const uint8_t kNxPipelineSeed[] = {${seed_data}};\n"
    "extern const uint32_t kNxPipelineSeedSize = sizeof(kNxPipelineSeed);\n")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/pipeline_seed.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/pipeline_seed.cpp" COPYONLY)
list(APPEND NG2_FILES "${CMAKE_CURRENT_BINARY_DIR}/pipeline_seed.cpp")

# Keep strict PPC floating-point flags. Spend the extra optimization time
# only on the renderer and partitions sampled frequently in the TU3 opening.
set_property(SOURCE "${NG2}/src/gpu/video.cpp" "${NG2}/src/gpu/video_draw_worker.cpp"
    "${NG2}/src/gpu/d3d_hooks.cpp" APPEND PROPERTY COMPILE_OPTIONS -O3)
set_property(SOURCE "${NG2}/src/frame_wait.cpp" APPEND PROPERTY COMPILE_OPTIONS -O3 -ffp-contract=off)
set(partition_map "${GUEST}/codegen.partition.json")
if(EXISTS "${partition_map}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${partition_map}")
    set(visibility_parts)
    set(motion_funcs 8235E1A0 837F22B8 837F38D8 823FD810 8247DAC8 82482F80 8371A9A0 8371EE68 83716C68
        8233D3F8 82473628 82857FE8 837EDDE8 837EF210 83810208
        823393F0 82471228 82473478 82484008 8368E470
        8231F548 837F3B98 837F3E48 8380D9E0
        82323658 82330B38 823CD9C8 83755278 8375C908
        82444308 82444148
        8380EBB8 823C1110 823BC100 823D5510 8375BCF0 823C0E68 823AFDC8 82450368)
    set(render_funcs 822F0758 822F07C8 822F09D8 82324AD0 82328D98 82327B88 8231D720
        8232AB30 8232AEE8 8232B020 822F02E8 8399E140 837548F0 822F4508 837E1778)
    set(material_funcs 837E3FD0 837F3580 837F3668 837F37A8 837EDF40 837EF500 837EE2A0 837EFF00)
    set(state_funcs 837E4448 837EC778 837EC688 8375A998 8375B4D0 8375A298 8375A3B8 8375A448 8375A328 8375A260 8375A200 8375AA00
        837670D8 837685B8 83768668 837687A8 837EE640)
    set(stage_funcs 837E1130 837EE8E8 837E11D8 837EFE30 8375C130 837E4278
        8375C6D0 8375C878 837E4618)
    set(lighting_funcs 82326D48 82326088 82327210 82327CA8 82328D98 82327B88 8231F8C8)
    set(bounds_funcs 82473A60 823D2930 823C08D8 823C26E0 823C0F10)
    set(effect_funcs 82346CC8 82346840)
    set(angle_funcs 822F6410 822F64C0 822F6570 822F6620)
    foreach(fn 837F11C8 837F1918 837F1120 822F3A98 822F2750 822F2870 822F27B8 822F15F8 8366C270 83672EE8 ${motion_funcs} ${render_funcs} ${stage_funcs} ${lighting_funcs} ${bounds_funcs} ${angle_funcs} ${effect_funcs} ${state_funcs} ${material_funcs} 82346E38 82342F30 8234BF58 8235D210 8233F768 8233F5E0)
        file(STRINGS "${partition_map}" line REGEX "\"${fn}\" *: *[0-9]+")
        string(REGEX REPLACE ".*: *([0-9]+).*" "\\1" part "${line}")
        list(APPEND visibility_parts "${GUEST}/ng2_recomp.${part}.cpp")
    endforeach()
    set(visibility "${CMAKE_CURRENT_BINARY_DIR}/visibility.cpp")
    add_custom_command(OUTPUT "${visibility}"
        COMMAND python3 "${CMAKE_CURRENT_LIST_DIR}/visibility.py" "${visibility}" ${visibility_parts} --motion ${motion_funcs} --render ${render_funcs}
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/ppc_cards.py" "${CMAKE_CURRENT_LIST_DIR}/native_stores.py"
                "${CMAKE_CURRENT_LIST_DIR}/visibility.py" "${CMAKE_CURRENT_LIST_DIR}/native_vmx.py"
                "${CMAKE_CURRENT_LIST_DIR}/tu3_render.py" "${CMAKE_CURRENT_LIST_DIR}/tu3_jobs.py"
                "${CMAKE_CURRENT_LIST_DIR}/tu3_instances.py" "${CMAKE_CURRENT_LIST_DIR}/tu3_material.py"
                "${CMAKE_CURRENT_LIST_DIR}/tu3_lighting.py"
                "${CMAKE_CURRENT_LIST_DIR}/tu3_effects.py"
                "${CMAKE_CURRENT_LIST_DIR}/tu3_angles.py"
                "${CMAKE_CURRENT_LIST_DIR}/tu3_stages.py"
                "${CMAKE_CURRENT_LIST_DIR}/tu3_states.py" "${CMAKE_CURRENT_LIST_DIR}/tu3_bounds.py"
                "${GUEST}/ng2_pch.h" ${visibility_parts} VERBATIM)
    list(APPEND NG2_FILES "${visibility}")
    set_property(SOURCE "${visibility}" APPEND PROPERTY COMPILE_OPTIONS -O3 -ffp-contract=off)
    set(hot_routines
        # Render thread, including stage visibility and D3D state updates.
        837F11C8 837F1918 82346E38 837EC778 822F09D8 837DFD98 83762290 837F22B8
        837687A8 83759978 837E3EC8 83760C60 837EC688 837E4278 822F07C8 837F1120
        8232C2B8 823280B0 837E4618 8233F768 8233F5E0 837F3668 83761008 837EDC80
        83760980 837548F0 822F6160
        # Animation, mixing and common runtime routines on the other cores.
        8377ACE0 8377C5E0 83978168 8380A9E8 8397A0A0 82346840 8380A4A8 83793FC0
        83977FE8 8380B2F0 83793D48 8377A908 83809E98 83781F58 8377EAC8 8377DD58)
    list(JOIN hot_routines "|" hot_pattern)
    file(STRINGS "${partition_map}" hot_entries REGEX "\"(${hot_pattern})\" *: *[0-9]+")
    set(hot_sources)
    foreach(entry IN LISTS hot_entries)
        string(REGEX REPLACE ".*: *([0-9]+).*" "\\1" partition "${entry}")
        list(APPEND hot_sources "${card_dir}/ng2_recomp.${partition}.cpp")
    endforeach()
    if(hot_sources)
        list(REMOVE_DUPLICATES hot_sources)
        set_property(SOURCE ${hot_sources} APPEND PROPERTY COMPILE_OPTIONS -O3)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            # GCC can't reuse the -O1 PCH at -O3 on AArch64. Still include
            # the Switch definitions before the generated code.
            set_property(SOURCE ${hot_sources} PROPERTY SKIP_PRECOMPILE_HEADERS ON)
            set_property(SOURCE ${hot_sources} APPEND PROPERTY COMPILE_OPTIONS
                "-include${NG2}/packaging/switch/ppc.h")
        endif()
    endif()
endif()
