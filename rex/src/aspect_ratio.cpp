// aspect_ratio.cpp - picture shapes other than 16:9, changed live (OPTIONS > DISPLAY "Aspect Ratio").
//
// Facts from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our own implementation.
//  - The render set-up sub_82184260 hard-codes a 1280 x 720 frame and passes {+0 width, +4 height, +16 aspect
//    (float)} to sub_8263D8D8. That stores the pixel shape (width / height) / aspect at +16 of the render view
//    object that sub_8263D818 returns (seen in the generated code, 2026-12-03).
//  - sub_8210A860 returns (f1) the field of view: it widens the camera's 4:3 one (0x827D9778 +188) for 16:9 as
//    2 atan(tan(fov / 2) * 4/3); for another shape the factor is ratio * 3/4. Not when the game uses its 4:3 field of
//    view as it is (byte 0x8370D991). The game's own degree / radian constants are used.
//  - The game's widescreen flag (byte 0x8370D672, set once from the video mode) is held at 0 below 16:10, as on a
//    4:3 TV.
// True widescreen (roadmap step 2, wide_frame - OFF, see the setting below): the frame itself is drawn at the shape in effect when the game starts
// - 720 lines, the width rounded to 16 (4:3 = 960, 16:10 = 1152, 21:9 = 1680) - instead of stretching 1280 x 720.
// tiling.cpp gives every 1280-wide render rectangle the same width. At most 1680: colour + depth must fit the 10 MB
// EDRAM in one pass (9.7 MB), so 32:9 gets the 21:9 frame, stretched the rest of the way. R39's widened frame
// crashed ~3 s in reading guest 0xA8; now that range reads as zeros (null_page.cpp), and the 1x single-tile render
// configs are widened too (R38 left them at 1280 - a theory for that crash; Saints Reborn widens them).
// The window shows the frame at the chosen shape (SDK patch 0006, present_aspect_x / _y, read at every frame).
// Live (R40): every frame the chosen shape is worked out ("Auto" = the shape of the monitor the game window is on)
// and, when it changes, written to the view object (+16), the window's shape and the field of view - a stretch of
// the start-up frame until the next start.

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/platform/env.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <string>

// Win32 calls declared by hand: <windows.h> clashes with names in the SDK / generated headers.
extern "C" {
struct SrAspPoint { long x, y; };
struct SrAspRect { long left, top, right, bottom; };
struct SrAspMonitorInfo { unsigned long cbSize; SrAspRect rcMonitor, rcWork; unsigned long dwFlags; };
__declspec(dllimport) void* __stdcall GetForegroundWindow();
__declspec(dllimport) unsigned long __stdcall GetWindowThreadProcessId(void*, unsigned long*);
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
__declspec(dllimport) void* __stdcall MonitorFromWindow(void*, unsigned long);
__declspec(dllimport) void* __stdcall MonitorFromPoint(SrAspPoint, unsigned long);
__declspec(dllimport) int __stdcall GetMonitorInfoW(void*, SrAspMonitorInfo*);
}

REXCVAR_DECLARE(bool, single_pass_rendering);  // tiling.cpp
// Off by default (R70 test, 21:9): the game sets up the wider frame without crashing now, but every resolve of the
// scene fails ("Resolve region 0 <= x < 1680 is outside the surface pitch 0") - a black 3D picture with the HUD on
// top. Theory: an object the game creates for the frame is missing at that width (R39's read of guest 0xA8 was a
// field of it; it reads 0 now). Kept for the investigation; parked (docs/ROADMAP.md).
REXCVAR_DEFINE_BOOL(wide_frame, false, "Saints Row",
                    "Experimental, broken (black picture): draw the frame at the picture shape chosen at start-up "
                    "instead of stretching 1280 x 720");
REXCVAR_DEFINE_STRING(aspect_ratio, "Auto", "Saints Row",
                      "Picture shape: Auto (the monitor's), 4:3, 5:4, 3:2, 16:10, 16:9 (the game's), 21:9 or 32:9");

struct AspectChoice {
  const char* name;
  int x, y;  // 0, 0 = Auto
};
extern const AspectChoice kAspectChoices[] = {{"Auto", 0, 0},    {"4:3", 4, 3},   {"5:4", 5, 4},
                                              {"3:2", 3, 2},     {"16:10", 16, 10}, {"16:9", 16, 9},
                                              {"21:9", 21, 9},   {"32:9", 32, 9}};
extern const int kAspectChoiceCount = 8, kAspectDefault = 0;

namespace {

constexpr float k169 = 16.0f / 9.0f;
constexpr uint32_t kWideFlag = 0x8370D672;

// Shape in effect (x : y); 16:9 = the game's own.
int g_x = 16, g_y = 9;
uint32_t g_view = 0;           // render view object (+16 pixel shape), from sub_8263D8D8
int g_frame_width = 0;         // true widescreen: the frame's width (0 = the game's 1280), fixed at start-up
float g_frame_ratio = k169;    // the frame's width / height (1280 / 720)
int g_applied_x = 0, g_applied_y = 0;
int g_wide_original = -1;      // the game's widescreen flag before we held it at 0
int g_monitor_x = 16, g_monitor_y = 9;
int g_monitor_poll = 0;

float LoadF(uint8_t* base, uint32_t a) {
  const uint32_t u = REX_LOAD_U32(a);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
void StoreF(uint8_t* base, uint32_t a, float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  REX_STORE_U32(a, u);
}

float Ratio() { return float(g_x) / float(g_y); }
bool Is169() { return std::fabs(Ratio() - k169) < 0.01f; }

// Monitor the game window is on (the main monitor until the window has focus); reduced to x : y.
void ReadMonitor(bool use_window) {
  void* monitor = nullptr;
  if (use_window) {
    void* w = GetForegroundWindow();
    unsigned long pid = 0;
    if (w && GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId())
      monitor = MonitorFromWindow(w, 2 /* MONITOR_DEFAULTTONEAREST */);
    if (!monitor) return;  // keep the last one
  } else {
    monitor = MonitorFromPoint({0, 0}, 1 /* MONITOR_DEFAULTTOPRIMARY */);
  }
  SrAspMonitorInfo info{};
  info.cbSize = sizeof(info);
  if (!monitor || !GetMonitorInfoW(monitor, &info)) return;
  const int w = int(info.rcMonitor.right - info.rcMonitor.left), h = int(info.rcMonitor.bottom - info.rcMonitor.top);
  if (w <= 0 || h <= 0) return;
  const int g = std::gcd(w, h);
  if (w / g != g_monitor_x || h / g != g_monitor_y)
    REXLOG_INFO("[saintsrow] aspect ratio: monitor {}x{} ({}:{})", w, h, w / g, h / g);
  g_monitor_x = w / g;
  g_monitor_y = h / g;
}

int ChoiceIndexOf(const std::string& name) {
  for (int i = 0; i < kAspectChoiceCount; ++i)
    if (name == kAspectChoices[i].name) return i;
  return kAspectDefault;
}

// The chosen shape -> g_x : g_y.
void Resolve() {
  const AspectChoice& c = kAspectChoices[ChoiceIndexOf(REXCVAR_GET(aspect_ratio))];
  if (c.x > 0) {
    g_x = c.x;
    g_y = c.y;
  } else {
    g_x = g_monitor_x;
    g_y = g_monitor_y;
  }
}

// Window shape (SDK patch 0006): 0 = the video mode's 16:9.
void ApplyWindowShape(bool startup) {
  const std::string x = Is169() ? "0" : std::to_string(g_x), y = Is169() ? "0" : std::to_string(g_y);
  if (startup) {  // the GPU plugin's settings aren't registered yet: REX_ environment variables
    rex::platform::env::set("REX_PRESENT_ASPECT_X", x);
    rex::platform::env::set("REX_PRESENT_ASPECT_Y", y);
  } else {
    rex::cvar::SetFlagByName("present_aspect_x", x);
    rex::cvar::SetFlagByName("present_aspect_y", y);
  }
}

}  // namespace

int AspectChoiceIndex(const std::string& name) { return ChoiceIndexOf(name); }
int AspectFrameWidth() { return g_frame_width; }  // tiling.cpp

// OnPreSetup, after saintsrow_options.txt.
void CaptureAspectAtStartup() {
  ReadMonitor(false);
  Resolve();
  ApplyWindowShape(true);
  g_applied_x = g_x;
  g_applied_y = g_y;
  if (REXCVAR_GET(wide_frame) && REXCVAR_GET(single_pass_rendering) && !Is169())
    g_frame_width = std::min(int(std::lround(720.0 * double(Ratio()) / 16.0)) * 16, 1680);
  REXLOG_INFO("[saintsrow] aspect ratio: {} -> {}:{}, frame {}x720", REXCVAR_GET(aspect_ratio), g_x, g_y,
              g_frame_width > 0 ? g_frame_width : 1280);
}

// Every frame (game thread): follow the chosen shape / the monitor, and hold the widescreen flag.
void AspectPerFrame(uint8_t* base) {
  if (++g_monitor_poll >= 30) {  // twice a second at 60 fps
    g_monitor_poll = 0;
    ReadMonitor(true);
  }
  Resolve();
  if (g_x != g_applied_x || g_y != g_applied_y) {
    g_applied_x = g_x;
    g_applied_y = g_y;
    ApplyWindowShape(false);
    if (g_view) StoreF(base, g_view + 16, g_frame_ratio / Ratio());
    REXLOG_INFO("[saintsrow] aspect ratio: now {}:{} (view {:08X} pixel shape {:.3f})", g_x, g_y, g_view,
                g_view ? LoadF(base, g_view + 16) : 0.0f);
  }
  const bool narrow = Ratio() < 1.5f;
  if (narrow) {
    if (g_wide_original < 0) g_wide_original = base[kWideFlag];
    if (base[kWideFlag] != 0) base[kWideFlag] = 0;
  } else if (g_wide_original >= 0) {
    base[kWideFlag] = uint8_t(g_wide_original);
    g_wide_original = -1;
  }
}

REX_EXTERN(__imp__sub_8263D818);
REX_EXTERN(__imp__sub_8263D8D8);
REX_EXTERN(sub_8263D8D8) {  // frame set-up: r3 -> {+0 width, +4 height, +16 aspect}
  const uint32_t s = ctx.r3.u32;
  const bool ours = s != 0 && REX_LOAD_U32(s + 4) == 720;
  if (ours) {
    if (g_frame_width > 0 && REX_LOAD_U32(s) == 1280) REX_STORE_U32(s, uint32_t(g_frame_width));
    g_frame_ratio = float(REX_LOAD_U32(s)) / 720.0f;
    StoreF(base, s + 16, Ratio());
  }
  __imp__sub_8263D8D8(ctx, base);
  if (!ours) return;
  {
    rex::CallFrame frame(ctx);  // the view object it filled (same thread, same call as the game's)
    __imp__sub_8263D818(frame.ctx, base);
    g_view = frame.ctx.r3.u32;
  }
  REXLOG_INFO("[saintsrow] aspect ratio: frame {}x720, view {:08X} pixel shape {:.3f} ({}:{})",
              REX_LOAD_U32(s), g_view, g_view ? LoadF(base, g_view + 16) : 0.0f, g_x, g_y);
}

REX_EXTERN(__imp__sub_8210A860);
REX_EXTERN(sub_8210A860) {  // field of view (f1)
  __imp__sub_8210A860(ctx, base);
  if (Is169() || base[0x8370D991] != 0) return;
  const float fov = LoadF(base, 0x827D9778 + 188);
  const double to_rad = double(LoadF(base, 0x8208973C)) * double(LoadF(base, 0x8202073C));
  const double from_rad = double(LoadF(base, 0x8203B42C)) * double(LoadF(base, 0x820896B8));
  ctx.f1.f64 = std::atan(std::tan(double(fov) * to_rad) * double(Ratio()) * 0.75) * from_rad;
}
