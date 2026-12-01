// Single-pass rendering (2026-12-01). Idea and addresses from Saints Reborn by Whompay
// (https://github.com/whompay/SaintsReborn, Apache License 2.0, render_fixes.cpp section 1).
//
// The game's render configs are 9 entries of 156 bytes at 0x827D6D38: +0 MSAA (0 / 1 / 2 = 1x / 2x / 4x),
// +12 tile count, +20..+32 tile rect x1 y1 x2 y2. The MSAA modes split the frame into 2-4 strips ("predicated
// tiling", because a 4x MSAA 720p frame doesn't fit in the Xbox's 10 MB of EDRAM) and replay the scene's commands
// once per strip. That is where our 800-wide strips, the remapped resolves and the strip seams come from.
// Before the game lays out its configs (sub_82183008), every config becomes 1x with one full-screen tile (config
// 0's rect). --keep-tiling = the game's original configs.
#include <windows.h>
#include "runtime.h"
#include <cstdint>

bool g_keepTiling = false;   // --keep-tiling (main.cpp)

extern "C" PPC_FUNC(__imp__sub_82183008);
PPC_FUNC(sub_82183008)
{
    constexpr uint32_t kConfigs = 0x827D6D38, kCount = 9, kSize = 156;
    if (!g_keepTiling)
    {
        uint32_t x2 = LD32(kConfigs + 28), y2 = LD32(kConfigs + 32);
        int changed = 0;
        for (uint32_t i = 0; i < kCount; i++)
        {
            uint32_t e = kConfigs + i * kSize;
            uint32_t msaa = LD32(e), tiles = LD32(e + 12);
            if (msaa == 0 && tiles == 1) continue;
            Log("   tiling: render config %u was MSAA %u with %u tiles -> 1x, one %ux%u tile\n", i, msaa, tiles, x2, y2);
            ST32(e, 0); ST32(e + 12, 1); ST32(e + 20, 0); ST32(e + 24, 0); ST32(e + 28, x2); ST32(e + 32, y2);
            changed++;
        }
        Log(">> single-pass rendering: %d render configs changed to one full-screen tile (%ux%u)\n", changed, x2, y2);
    }
    __imp__sub_82183008(ctx, base);
}
