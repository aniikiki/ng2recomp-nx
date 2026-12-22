# The NRO and the Linux smoke test run these same game hooks.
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
    extras.cpp mods.cpp camera.cpp cheats.cpp screen_shake.cpp)
list(TRANSFORM NG2_FILES PREPEND "${NG2}/src/")
