// Xenos (Xbox 360 GPU) shader microcode -> HLSL (Shader Model 5) translator.
// Our own code. Format reference: Xenia's src/xenia/gpu/ucode.h (BSD licence, https://xenia.jp).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct XenosTranslation
{
    bool ok = false;
    std::string error;          // why translation failed (unsupported control flow etc.)
    std::string hlsl;           // the generated shader, entry point "main"
    // Resources the shader uses (for the renderer):
    uint32_t textureMask = 0;   // texture fetch constants used (bit n = slot n)
    uint8_t textureDim[32] = {};// 0 = 1D, 1 = 2D, 2 = 3D/stacked, 3 = cube
    bool usesVertexFetch = false;
    std::vector<uint32_t> vertexFetchSlots;   // vertex fetch constants read (slot = index * 3 + sel; 2 dwords each)
    bool writesDepth = false;
    bool usesMemexport = false;   // writes export registers 32-37 (eA / eM0-4): the shader stores data to memory
    uint32_t colorMask = 0;     // pixel shader: colour exports written (bit n = target n)
    uint32_t instructionCount = 0;
};

// How constants read at a relative index (c[N + a0], c[N + aL]) are written. The Windows shader compiler
// crashed on mode 0 for skinned-mesh vertex shaders; the shader check tries the others.
//   0: c[(N + a0) & 255]   1: c[uint(N + a0) & 255u]   2: xe_cfloat.Load(...) from a Buffer<float4>
//   (t40 in vertex shaders, t41 in pixel shaders)
struct XenosOptions { int relativeConstMode = 2; bool trace = false; };   // trace: record every result at one pixel (diagnostics)   // 2: the only form that compiles all skinned shaders (shader check 2026-11-26)

// words: microcode as 32-bit values (host order, i.e. already byte-swapped from guest memory).
XenosTranslation TranslateXenosShader(const uint32_t* words, uint32_t count, bool pixelShader,
                                      const XenosOptions& options = XenosOptions());
