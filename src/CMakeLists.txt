# The 32-bit compatibility launcher (PIRATES_COMPATIBILITY_LAUNCHER): it
# starts the player's own Windows program with DXVK beside it. It isn't the
# recompiled game.
add_executable(PiratesLauncher WIN32
    main.cpp platform.cpp vulkan.cpp display.cpp
    dxvk.cpp fsr.cpp steam.cpp graphics.cpp graphics.rc
)
target_compile_features(PiratesLauncher PRIVATE cxx_std_23)
set_property(TARGET PiratesLauncher PROPERTY COMPILE_WARNING_AS_ERROR ON)
target_compile_definitions(PiratesLauncher PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(PiratesLauncher PRIVATE Vulkan::Headers user32 gdi32 shell32 ole32 uuid advapi32)
if(MSVC)
    set_property(TARGET PiratesLauncher PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    target_compile_options(PiratesLauncher PRIVATE /W4 /permissive- /utf-8)
endif()

install(TARGETS PiratesLauncher RUNTIME DESTINATION . COMPONENT Launcher)
install(FILES ${PROJECT_SOURCE_DIR}/docs/compatibility-launcher.md DESTINATION . RENAME README.md COMPONENT Launcher)
install(FILES ${PROJECT_SOURCE_DIR}/native/README.md DESTINATION native COMPONENT Launcher)
install(PROGRAMS ${PROJECT_SOURCE_DIR}/linux/run-pirates.sh DESTINATION linux COMPONENT Launcher)
