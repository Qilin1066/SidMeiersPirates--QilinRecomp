# qilin_d3d9_replay (Windows, for developers): a recording of the game's Direct3D calls, drawn with Windows' Direct3D 9
# and with ours. Built only when asked for; not in any download.
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND TARGET qilin_d3d9_device)
    set(replay_dir ${CMAKE_CURRENT_LIST_DIR})
    add_executable(qilin_d3d9_replay EXCLUDE_FROM_ALL ${replay_dir}/replay.cpp ${replay_dir}/player.cpp
        ${replay_dir}/own_device.cpp ${replay_dir}/system_device.cpp)
    target_include_directories(qilin_d3d9_replay PRIVATE ${PIRATES_ROOT}/recomp/runtime)
    target_link_libraries(qilin_d3d9_replay PRIVATE qilin_d3d9_device PiratesD3d9Guest qilin_gfx qilin_warnings)
endif()
