#pragma once
#include <cstdint>
#include <vector>
struct TexInfo { uint32_t slot, address, width, height, pitch, format, endian; bool tiled; uint32_t offX = 0, offY = 0; };   // off: packed-mip position (texels)
void StartWindow();
void PresentFrame(const std::vector<TexInfo>& textures, uint32_t frame, uint64_t draws);
bool IsGameWindowFocused();
bool IsMouseCaptured();                                  // the game window has the mouse (click to capture, Alt to release)
void TakeMouseInput(int& dx, int& dy, int& wheel);     // raw mouse movement and wheel since the last call
