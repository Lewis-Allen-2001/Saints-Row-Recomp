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
add_executable(SaintsRowPC main.cpp kernel.cpp kernel_stubs.cpp kernel_crt.cpp kernel_fs.cpp kernel_threads.cpp gpu.cpp video.cpp audio.cpp memory.cpp input.cpp net.cpp xenos_hlsl.cpp shader_check.cpp renderer.cpp)
target_link_libraries(SaintsRowPC PRIVATE ppc_game XenonUtils winmm d3dcompiler d3d12 dxgi xaudio2 ole32)
target_compile_options(SaintsRowPC PRIVATE /arch:AVX -Wno-unused-parameter)
target_compile_definitions(SaintsRowPC PRIVATE SR_GAME_DIR="${GAME_DIR}" NOMINMAX)
target_link_options(SaintsRowPC PRIVATE /STACK:0x4000000)
