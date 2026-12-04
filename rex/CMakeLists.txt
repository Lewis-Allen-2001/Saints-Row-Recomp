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
    src/renderdoc_capture.cpp
    src/wait_spin.cpp
    src/kbm_layout.cpp
    src/kbm_glyphs.cpp
    src/native_crt.cpp
    src/profiler.cpp
    src/profiler_win.cpp
)

if(WIN32)
    add_executable(saintsrow WIN32 ${SAINTSROW_SOURCES})
else()
    add_executable(saintsrow ${SAINTSROW_SOURCES})
endif()

rexglue_setup_target(saintsrow)
