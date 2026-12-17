// Single-pass rendering (2026-12-01) - our port of runtime/tiling.cpp to the ReXGlue project.
// Idea and addresses from Saints Reborn by Whompay (Apache License 2.0), see THIRD_PARTY_NOTICES.md.
//
// The game's 9 render configs (156 bytes each at 0x827D6D38: +0 MSAA mode, +12 tile count, +20..+32 tile rect) use
// 2x / 4x MSAA split into strips ("predicated tiling"). Before sub_82183008 lays them out, every config becomes 1x
// with one full-screen tile. Theory for this port: the black squares on character edges are MSAA edge samples
// coming out wrong, and they go away without MSAA.
#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>

#include <cstdint>

int AspectFrameWidth();  // aspect_ratio.cpp: the frame's width with true widescreen (0 = the game's 1280)

REXCVAR_DEFINE_BOOL(single_pass_rendering, true, "Saints Row",
                    "Draw each frame in one pass without MSAA strips (predicated tiling off)");

REX_EXTERN(__imp__sub_82183008);  // the original (recompiled) function
REX_EXTERN(sub_82183008) {
  if (!REXCVAR_GET(single_pass_rendering)) {
    __imp__sub_82183008(ctx, base);
    return;
  }
  constexpr uint32_t kConfigs = 0x827D6D38, kCount = 9, kSize = 156;
  uint32_t x2 = REX_LOAD_U32(kConfigs + 28);
  const uint32_t y2 = REX_LOAD_U32(kConfigs + 32);
  // True widescreen (aspect_ratio.cpp): the frame is wider / narrower than 1280, so every 1280-wide rectangle gets
  // its width - the 1x single-tile configs too (as Saints Reborn does; R38 left those at 1280).
  const int frame_width = AspectFrameWidth();
  const bool widen = frame_width > 0 && x2 == 1280;
  if (widen) x2 = uint32_t(frame_width);
  for (uint32_t i = 0; i < kCount; i++) {
    const uint32_t e = kConfigs + i * kSize;
    // Configs that are already 1x with one tile keep their own rectangle (2026-12-02): overwriting them with the
    // screen's 1280 x 720 broke the ones with other sizes - the cutscene depth of field blurred the whole frame and
    // tree shadows were missing (ours vs Saints Reborn screenshots; they skip these configs too).
    if (REX_LOAD_U32(e) == 0 && REX_LOAD_U32(e + 12) == 1) {
      if (widen && REX_LOAD_U32(e + 28) == 1280) REX_STORE_U32(e + 28, x2);
      continue;
    }
    REX_STORE_U32(e, 0);        // no MSAA
    REX_STORE_U32(e + 12, 1);   // one tile
    REX_STORE_U32(e + 20, 0);   // covering the whole screen
    REX_STORE_U32(e + 24, 0);
    REX_STORE_U32(e + 28, x2);
    REX_STORE_U32(e + 32, y2);
  }
  __imp__sub_82183008(ctx, base);
}
