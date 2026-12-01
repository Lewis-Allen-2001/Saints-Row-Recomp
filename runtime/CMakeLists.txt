cmake_minimum_required(VERSION 3.20)
project(SaintsRowPC C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(KIT ${CMAKE_CURRENT_SOURCE_DIR}/..)
get_filename_component(GAME_DIR "${KIT}/../Saints Row (World) (En,Fr,De,Es,It)" ABSOLUTE)

# XenonUtils (XEX decryption/loading) from XenonRecomp
add_subdirectory(${KIT}/deps/XenonRecomp xenon EXCLUDE_FROM_ALL)

# The recompiled game code (131 generated files)
file(GLOB PPC_SOURCES ${KIT}/ppc/ppc_recomp.*.cpp)
add_library(ppc_game STATIC ${PPC_SOURCES} ${KIT}/ppc/ppc_func_mapping.cpp)
target_include_directories(ppc_game PUBLIC ${KIT}/ppc ${KIT}/deps/XenonRecomp/thirdparty/simde)
target_compile_options(ppc_game PRIVATE -w /arch:AVX "/FI${CMAKE_CURRENT_SOURCE_DIR}/ppc_overrides.h")
target_precompile_headers(ppc_game PRIVATE ${KIT}/ppc/ppc_recomp_shared.h)

# The PC runtime
add_executable(SaintsRowPC main.cpp kernel.cpp kernel_stubs.cpp kernel_crt.cpp kernel_fs.cpp kernel_threads.cpp gpu.cpp video.cpp audio.cpp memory.cpp input.cpp net.cpp xenos_hlsl.cpp shader_check.cpp renderer.cpp xma.cpp memscan.cpp effects_diag.cpp tiling.cpp occlusion.cpp)
target_link_libraries(SaintsRowPC PRIVATE ppc_game XenonUtils winmm d3dcompiler d3d12 dxgi xaudio2 ole32)
target_compile_options(SaintsRowPC PRIVATE /arch:AVX -Wno-unused-parameter)
target_compile_definitions(SaintsRowPC PRIVATE SR_GAME_DIR="${GAME_DIR}" NOMINMAX)
target_link_options(SaintsRowPC PRIVATE /STACK:0x4000000)

# FFmpeg (XMA sound decoding): downloaded by build_exe.ps1 into deps/ffmpeg. Without it the game runs silent.
set(FFMPEG_DIR ${KIT}/deps/ffmpeg)
if (EXISTS ${FFMPEG_DIR}/include/libavcodec/avcodec.h)
  target_include_directories(SaintsRowPC PRIVATE ${FFMPEG_DIR}/include)
  target_link_libraries(SaintsRowPC PRIVATE ${FFMPEG_DIR}/lib/avcodec.lib ${FFMPEG_DIR}/lib/avutil.lib)
  target_compile_definitions(SaintsRowPC PRIVATE SR_HAVE_FFMPEG)
  file(GLOB FFMPEG_DLLS ${FFMPEG_DIR}/bin/*.dll)
  add_custom_command(TARGET SaintsRowPC POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} $<TARGET_FILE_DIR:SaintsRowPC>)
  message(STATUS "FFmpeg found: XMA sound enabled")
else()
  message(STATUS "FFmpeg not found in deps/ffmpeg: XMA sound disabled")
endif()
