// Mouse camera (2026-12-01): the mouse turns the on-foot / vehicle camera directly, instead of pretending to be a
// thumbstick. Our own code; the camera addresses come from Saints Reborn's notes (Apache License 2.0, see
// docs/SAINTSREBORN_NOTES.md item 5 and THIRD_PARTY_NOTICES.md).
//
// sub_8210D518 updates the third-person camera once per frame, f1 = frame time in seconds. The camera object is at
// 0x827D9778: +320 horizontal and +336 vertical turn input. While it runs, the game's stick-style acceleration is
// switched off (slow-pan multipliers at 0x827D9348 / 0x827D934C set to 1, fast-pan threshold at 0x827D9350 set out of
// reach) and put back afterwards, so the turn is exactly what the mouse moved.
// The cursor is captured (hidden, kept in the window) while the game window has focus; Alt+Tab releases it.
#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>

// Win32 calls declared by hand: <windows.h> clashes with names in the SDK / generated headers.
extern "C" {
struct SrPoint { long x, y; };
struct SrRect { long left, top, right, bottom; };
__declspec(dllimport) void* __stdcall GetForegroundWindow();
__declspec(dllimport) unsigned long __stdcall GetWindowThreadProcessId(void*, unsigned long*);
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
__declspec(dllimport) int __stdcall IsIconic(void*);
__declspec(dllimport) int __stdcall GetClientRect(void*, SrRect*);
__declspec(dllimport) int __stdcall GetWindowRect(void*, SrRect*);
__declspec(dllimport) int __stdcall ClientToScreen(void*, SrPoint*);
__declspec(dllimport) int __stdcall GetCursorPos(SrPoint*);
__declspec(dllimport) int __stdcall SetCursorPos(int, int);
__declspec(dllimport) int __stdcall ClipCursor(const SrRect*);
__declspec(dllimport) int __stdcall ShowCursor(int);
}

REXCVAR_DEFINE_INT32(mouse_sensitivity, 100, "Saints Row",
                     "Mouse camera speed in percent (100 = 0.001 rad per mouse count); OPTIONS > DISPLAY")
    .range(10, 1000);

namespace {
constexpr uint32_t kCamera = 0x827D9778, kSlowPanH = 0x827D9348, kSlowPanV = 0x827D934C, kFastPanThreshold = 0x827D9350;

bool g_captured = false;

float LoadF(uint8_t* base, uint32_t a) { uint32_t u = REX_LOAD_U32(a); float f; memcpy(&f, &u, 4); return f; }
void StoreF(uint8_t* base, uint32_t a, float f) { uint32_t u; memcpy(&u, &f, 4); REX_STORE_U32(a, u); }

void* OurFocusedWindow() {
  void* w = GetForegroundWindow();
  unsigned long pid = 0;
  if (w) GetWindowThreadProcessId(w, &pid);
  return pid == GetCurrentProcessId() ? w : nullptr;
}

}  // namespace

// When the gameplay camera last ran (it stops while a screen pauses the game) - kbm_layout.cpp's map test - and when
// the mouse last moved (button prompts follow the device used last).
std::atomic<int64_t> g_camera_last_ms{0}, g_mouse_moved_ms{0};
int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Mouse movement since the last call, in counts; re-centres the cursor. 0,0 when the window isn't focused.
// Shared with kbm_layout.cpp (weapon wheel, pause map), which takes the mouse while it uses it.
void MouseReadDelta(double& dx, double& dy) {
  dx = dy = 0;
  void* w = OurFocusedWindow();
  if (!w || IsIconic(w)) {
    if (g_captured) { ClipCursor(nullptr); g_captured = false; }
    return;
  }
  SrRect rc; GetClientRect(w, &rc);
  SrPoint c{ (rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2 };
  ClientToScreen(w, &c);
  SrPoint p; GetCursorPos(&p);
  if (g_captured) { dx = p.x - c.x; dy = p.y - c.y; }
  if (std::abs(dx) + std::abs(dy) > 2) g_mouse_moved_ms.store(NowMs());  // button prompts: the mouse was used
  SrRect clip; GetWindowRect(w, &clip);
  ClipCursor(&clip);
  SetCursorPos(c.x, c.y);
  if (!g_captured) { g_captured = true; while (ShowCursor(0) >= 0) {} }
}

int64_t CameraIdleMs() { return NowMs() - g_camera_last_ms.load(); }
int64_t MouseIdleMs() { return NowMs() - g_mouse_moved_ms.load(); }

bool KbmRadialActive();  // kbm_layout.cpp: the Q weapon wheel is open (the mouse points at it)
bool KbmMouseTaken();    // kbm_layout.cpp: the mouse is used by the wheel / the pause map

REX_EXTERN(__imp__sub_8210D518);  // the original (recompiled) function
REX_EXTERN(sub_8210D518) {
  g_camera_last_ms.store(NowMs());
  if (KbmRadialActive()) {
    // Weapon wheel open: the right stick carries the mouse pointer, so the camera doesn't turn with it.
    StoreF(base, kCamera + 320, 0.0f);
    StoreF(base, kCamera + 324, 0.0f);
    StoreF(base, kCamera + 336, 0.0f);
  }
  double dx = 0, dy = 0;
  if (!KbmMouseTaken()) MouseReadDelta(dx, dy);
  const double dt = ctx.f1.f64 > 1e-4 ? ctx.f1.f64 : 1.0 / 30.0;
  const float slowH = LoadF(base, kSlowPanH), slowV = LoadF(base, kSlowPanV), fast = LoadF(base, kFastPanThreshold);
  if (dx != 0 || dy != 0) {
    StoreF(base, kSlowPanH, 1.0f);
    StoreF(base, kSlowPanV, 1.0f);
    StoreF(base, kFastPanThreshold, 10.0f);
    StoreF(base, kCamera + 320, float(dx * 0.001 * (REXCVAR_GET(mouse_sensitivity) / 100.0) / dt));
    StoreF(base, kCamera + 336, float(dy * 0.001 * (REXCVAR_GET(mouse_sensitivity) / 100.0) / dt));
  }
  __imp__sub_8210D518(ctx, base);
  StoreF(base, kSlowPanH, slowH);
  StoreF(base, kSlowPanV, slowV);
  StoreF(base, kFastPanThreshold, fast);
}
