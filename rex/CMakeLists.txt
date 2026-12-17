# saintsrow - ReXGlue Recompiled Project
#
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
project(saintsrow LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# Sources
set(SAINTSROW_SOURCES
    src/main.cpp
    src/tiling.cpp
    src/mouse_camera.cpp
    src/shadow_size.cpp
    src/startup_settings.cpp
    src/frame_rate.cpp
    src/shadow_lock_fix.cpp
    src/options_menu.cpp
    src/aspect_ratio.cpp
    src/wait_spin.cpp
    src/kbm_layout.cpp
    src/kbm_glyphs.cpp
    src/native_crt.cpp
    src/occlusion.cpp
    src/profiler.cpp
    src/profiler_win.cpp
    src/gpu_select_win.cpp
    src/null_page.cpp
)

if(WIN32)
    add_executable(saintsrow WIN32 ${SAINTSROW_SOURCES})
else()
    add_executable(saintsrow ${SAINTSROW_SOURCES})
endif()

rexglue_setup_target(saintsrow)

# The game's own icon (rex_setup.ps1 takes it out of default.xex into out/icon - never committed). The first icon
# in the exe is also the one the game window and taskbar use.
set(SAINTSROW_ICON "${CMAKE_CURRENT_SOURCE_DIR}/out/icon/saintsrow.ico")
if(WIN32 AND EXISTS "${SAINTSROW_ICON}")
    enable_language(RC)
    set(SAINTSROW_ICON_RC "${CMAKE_CURRENT_BINARY_DIR}/saintsrow_icon.rc")
    file(CONFIGURE OUTPUT "${SAINTSROW_ICON_RC}" CONTENT "1 ICON \"${SAINTSROW_ICON}\"\n")
    target_sources(saintsrow PRIVATE "${SAINTSROW_ICON_RC}")
endif()
