// Direct3D 12 renderer for the virtual Xenos GPU (step 6c, first version).
// Draws the game's draw calls with the translated shaders into a 1280x720 target and shows it in the window.
#pragma once
#include <cstdint>
#include <vector>

struct XeDraw
{
    uint32_t primType = 0;          // VGT_DRAW_INITIATOR prim_type
    uint32_t sourceSelect = 0;      // 0 = indices in memory (DMA), 1 = immediate, 2 = auto (0, 1, 2, ...)
    uint32_t indexCount = 0;
    bool index32 = false;
    uint32_t indexAddress = 0;      // physical address (DMA)
    uint32_t indexEndian = 0;
    uint32_t indexBufferBytes = 0;
};

// Shader microcode for a hash (kept by gpu.cpp when the game loads it).
struct XeShaderCode { uint64_t hash; const std::vector<uint32_t>* words; };

bool RendererEnabled();                       // false when --no-renderer is given or start-up failed
void RendererSetDisabled();                   // --no-renderer
void RendererDraw(const uint32_t* regs, const XeDraw& draw, XeShaderCode vs, XeShaderCode ps);
void RendererSwap(uint32_t frontBuffer, uint32_t width, uint32_t height);   // end of frame (VdSwap): show this image
void RendererStatus(char* buf, size_t n);     // one line for the window title / log
