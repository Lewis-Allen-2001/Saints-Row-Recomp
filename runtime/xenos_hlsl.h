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
    bool writesDepth = false;
    uint32_t colorMask = 0;     // pixel shader: colour exports written (bit n = target n)
    uint32_t instructionCount = 0;
};

// words: microcode as 32-bit values (host order, i.e. already byte-swapped from guest memory).
XenosTranslation TranslateXenosShader(const uint32_t* words, uint32_t count, bool pixelShader);
