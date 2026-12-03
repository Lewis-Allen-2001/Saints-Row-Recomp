// aspect_ratio.cpp - picture shapes other than 16:9 (2026-12-03; OPTIONS > DISPLAY "Aspect Ratio (restart)").
//
// Facts from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our own implementation.
//  - The render set-up sub_82184260 hard-codes a 1280 x 720 frame and passes {+0 width, +4 height, +16 aspect
//    (float)} to sub_8263D8D8, which sizes the frame buffers. We change only the aspect: widening the frame crashed
//    (see the hook), so the 1280 x 720 frame is stretched to the chosen shape by the window.
//  - sub_8210A860 returns (f1) the field of view: it widens the camera's 4:3 one (0x827D9778 +188) for 16:9 as
//    2 atan(tan(fov / 2) * 4/3); for another shape the factor is ratio * 3/4. Not when the game uses its 4:3 field of
//    view as it is (byte 0x8370D991). The game's own degree / radian constants are used.
//  - The game's widescreen flag (byte 0x8370D672, set once from the video mode) is held at 0 below 16:10, as on a
//    4:3 TV.
//  - The window shows the frame at that shape: SDK patch 0006 present_aspect_x / _y.
// The shape in effect is the one chosen when the game started (frame buffers are made once).

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform/env.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

REXCVAR_DEFINE_STRING(aspect_ratio, "16:9", "Saints Row",
                      "Picture shape: 4:3, 5:4, 3:2, 16:10, 16:9 (the game's) or 21:9; applies at the next start");

struct AspectChoice {
  const char* name;
  int x, y;
};
extern const AspectChoice kAspectChoices[] = {{"4:3", 4, 3},     {"5:4", 5, 4},   {"3:2", 3, 2},
                                              {"16:10", 16, 10}, {"16:9", 16, 9}, {"21:9", 21, 9}};
extern const int kAspectChoiceCount = 6, kAspectDefault = 4;

namespace {

int g_running = kAspectDefault;  // the shape in effect this session

float LoadF(uint8_t* base, uint32_t a) {
  const uint32_t u = REX_LOAD_U32(a);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

float Ratio() { return float(kAspectChoices[g_running].x) / float(kAspectChoices[g_running].y); }

}  // namespace

int AspectChoiceIndex(const std::string& name) {
  for (int i = 0; i < kAspectChoiceCount; ++i)
    if (name == kAspectChoices[i].name) return i;
  return kAspectDefault;
}

// Width the chosen shape would have at 720 lines; 0 = the game's own 16:9. Only used to say a shape is chosen:
// the frame itself stays 1280 wide (see sub_8263D8D8 below).
int AspectFrameWidth() {
  if (g_running == kAspectDefault) return 0;
  return int(std::lround(720.0 * Ratio() / 16.0)) * 16;
}

// OnPreSetup, after saintsrow_options.txt: fix the shape for this session and tell the window (the GPU plugin's
// settings aren't registered yet: REX_ environment variables).
void CaptureAspectAtStartup() {
  g_running = AspectChoiceIndex(REXCVAR_GET(aspect_ratio));
  if (g_running != kAspectDefault) {
    rex::platform::env::set("REX_PRESENT_ASPECT_X", std::to_string(kAspectChoices[g_running].x));
    rex::platform::env::set("REX_PRESENT_ASPECT_Y", std::to_string(kAspectChoices[g_running].y));
  }
  REXLOG_INFO("[saintsrow] aspect ratio: {} (frame width {})", kAspectChoices[g_running].name,
              AspectFrameWidth() ? AspectFrameWidth() : 1280);
}

// Every frame: widescreen flag off below 16:10.
void AspectPerFrame(uint8_t* base) {
  if (g_running != kAspectDefault && Ratio() < 1.5f && base[0x8370D672] != 0) base[0x8370D672] = 0;
}

REX_EXTERN(__imp__sub_8263D8D8);
REX_EXTERN(sub_8263D8D8) {  // size the frame buffers: r3 -> {+0 width, +4 height, +16 aspect}
  const int width = AspectFrameWidth();
  const uint32_t s = ctx.r3.u32;
  if (width > 0 && s != 0 && REX_LOAD_U32(s + 4) == 720) {
    const float ratio = Ratio();
    uint32_t bits;
    std::memcpy(&bits, &ratio, 4);
    // The frame keeps its 1280 x 720 size: widening it (R39, 1680 for 21:9) crashed ~3 s in with a null read
    // (theory: buffers the game sizes for 1280 wide). Only the shape the camera uses changes; the window stretches
    // the frame to the chosen shape (SDK patch 0006).
    REXLOG_INFO("[saintsrow] aspect ratio: frame stays {}x720, camera aspect {:.3f} (was {:.3f})", REX_LOAD_U32(s),
                ratio, LoadF(base, s + 16));
    REX_STORE_U32(s + 16, bits);
  }
  __imp__sub_8263D8D8(ctx, base);
}

REX_EXTERN(__imp__sub_8210A860);
REX_EXTERN(sub_8210A860) {  // field of view (f1)
  __imp__sub_8210A860(ctx, base);
  if (AspectFrameWidth() == 0 || base[0x8370D991] != 0) return;
  const float fov = LoadF(base, 0x827D9778 + 188);
  const double to_rad = double(LoadF(base, 0x8208973C)) * double(LoadF(base, 0x8202073C));
  const double from_rad = double(LoadF(base, 0x8203B42C)) * double(LoadF(base, 0x820896B8));
  ctx.f1.f64 = std::atan(std::tan(double(fov) * to_rad) * double(Ratio()) * 0.75) * from_rad;
}
