# saintsrow - ReXGlue Recompiled Project (SDK v0.15)
#
# The SDK package provides rexglue_project (code generation from default.xex) and rexglue_setup_target.

cmake_minimum_required(VERSION 3.25)
project(saintsrow LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(rexglue 0.15.0 REQUIRED CONFIG)
# The generated game code goes to out/generated-v15 (never committed). SDK v0.10's stays in generated/default, so
# switching between this branch and main doesn't recompile the whole game.
rexglue_project(saintsrow OUTPUT_DIR out/generated-v15)

# Sources. The hooks have to be linked into the exe itself (or an OBJECT library), never through a static library.
set(SAINTSROW_SOURCES
    src/main.cpp
    src/settings.cpp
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
