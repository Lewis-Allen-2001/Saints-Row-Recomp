// frame_rate.cpp - 60 fps (2026-12-02).
//
// Facts used (addresses from Saints Reborn by Whompay, Apache 2.0, which ports the community "Unlock FPS" patch by
// illusion and Tervel; the Havok step idea is from the Saints Row 2 Juiced Patch / xenia-canary patch by Clippy95,
// Tervel and uzis, MIT - see THIRD_PARTY_NOTICES.md). Our own implementation:
//  - The game keeps a minimum and maximum frame time (floats at 0x827AA6D8 / 0x827AA6DC). The minimum, 1/30 s, is
//    what holds it at 30 fps. Two functions store the pair: sub_82201668 every frame (limit float at 0x8208A064) and
//    sub_82370A68 after loading (limit at 0x8202073C). After each, minimum = 0 and maximum = that limit, so the game
//    runs as fast as presentation allows (vsync: the display's rate).
//  - Physics runs in fixed steps of Havok_step_time (float at 0x8370DC9C). At more than 30 fps less than one step
//    fits a frame, so physics objects (cutscene props, doors) only move every other frame. The step follows the real
//    frame time instead: one step per frame up to 60 fps, two per frame between 30 and 60, the game's own value below
//    30. Set after the per-frame render entry sub_8262FFE0.
// Settings: fps_unlock (default true; false = the original 30 fps), havok_step_fix (default true).

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_BOOL(fps_unlock, true, "Saints Row", "Lift the game's 30 fps cap (runs at the display's rate)");
REXCVAR_DEFINE_INT32(fps_limit, 60, "Saints Row",
                     "Frame rate cap with even frame pacing (0 = no cap; the game otherwise swings 50-130 fps)")
    .range(0, 360);
REXCVAR_DEFINE_BOOL(havok_step_fix, true, "Saints Row",
                    "Physics step follows the frame rate (keeps cutscene props and doors smooth above 30 fps)");

// Win32 high-resolution waitable timer (declared by hand: windows.h clashes with the SDK headers).
extern "C" {
__declspec(dllimport) void* __stdcall CreateWaitableTimerExW(void*, const wchar_t*, unsigned long, unsigned long);
__declspec(dllimport) int __stdcall SetWaitableTimer(void*, const long long*, long, void*, void*, int);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void*, unsigned long);
}

void PollShadowHotkey(uint8_t* base);  // startup_settings.cpp
void OptionsMenuPoll(uint8_t* base);   // options_menu.cpp
void EnforceGameSettings(uint8_t* base);  // startup_settings.cpp
void RenderDocPoll();                    // renderdoc_capture.cpp
void FileReadStatsPoll();                // wait_spin.cpp
void ProfilerPoll();                     // profiler.cpp

namespace {

constexpr uint32_t kFrameTimeMin = 0x827AA6D8, kFrameTimeMax = 0x827AA6DC, kHavokStep = 0x8370DC9C;

float LoadF(uint8_t* base, uint32_t a) {
  uint32_t u = REX_LOAD_U32(a);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
void StoreF(uint8_t* base, uint32_t a, float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  REX_STORE_U32(a, u);
}

void Unlock(uint8_t* base, uint32_t limit_addr) {
  if (!REXCVAR_GET(fps_unlock)) return;
  StoreF(base, kFrameTimeMin, 0.0f);
  StoreF(base, kFrameTimeMax, LoadF(base, limit_addr));
}

// Frame rate log: every 10 s, average fps, the slowest frame and how many frames took over 20 ms (below 50 fps) -
// so dips in crowded areas show up as numbers in the log ("[saintsrow] fps").
std::atomic<float> g_fps{0.0f};  // smoothed, for the FPS counter (CurrentFps)

void FrameStats(double dt) {
  static double sum = 0.0, worst = 0.0, window = 0.0;
  static uint32_t frames = 0, slow = 0, lines = 0;
  if (dt <= 0.0 || dt > 5.0) return;  // loading screens / pauses
  const float cur = g_fps.load(std::memory_order_relaxed), now_fps = float(1.0 / dt);
  g_fps.store(cur <= 0.0f ? now_fps : cur + (now_fps - cur) * 0.05f, std::memory_order_relaxed);
  sum += dt;
  window += dt;
  ++frames;
  if (dt > worst) worst = dt;
  if (dt > 0.020) ++slow;
  if (window >= 10.0) {
    if (lines++ < 2000) {
      REXLOG_INFO("[saintsrow] fps: average {:.1f}, slowest frame {:.1f} ms, {} of {} frames over 20 ms",
                  frames / sum, worst * 1000.0, slow, frames);
    }
    sum = worst = window = 0.0;
    frames = slow = 0;
  }
}

// 60 fps cap (2026-12-02, R23): measured 120-130 fps in calm areas and 51-58 in crowds - the swing itself feels like
// stutter. Frames are released on a fixed 1/fps_limit grid: a high-resolution waitable timer sleeps until ~1 ms
// before the deadline, a short spin does the rest. A frame that is late resets the grid (no catch-up bursts).
void PaceFrame() {
  const int32_t limit = REXCVAR_GET(fps_limit);
  if (limit <= 0) return;
  using clock = std::chrono::steady_clock;
  static clock::time_point next = clock::now();
  static void* timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2 /* HIGH_RESOLUTION */, 0x1F0003 /* ALL_ACCESS */);
  const auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / limit));
  next += period;
  auto now = clock::now();
  if (next <= now) {  // late (or the cap was just changed): start a new grid from now
    next = now;
    return;
  }
  const auto sleep_for = next - now - std::chrono::milliseconds(1);
  if (timer && sleep_for > clock::duration::zero()) {
    const long long due = -std::chrono::duration_cast<std::chrono::nanoseconds>(sleep_for).count() / 100;  // 100 ns
    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, 0)) WaitForSingleObject(timer, 0xFFFFFFFF);
  }
  while (clock::now() < next) {
  }
}

void HavokStep(uint8_t* base) {
  static float original = 0.0f;
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  const double dt = std::chrono::duration<double>(now - last).count();
  last = now;
  FrameStats(dt);
  if (original == 0.0f) {
    const float cur = LoadF(base, kHavokStep);
    if (!(cur > 0.001f && cur < 0.1f)) return;  // the game hasn't set it up yet
    original = cur;
    REXLOG_INFO("[saintsrow] Havok step: game value {:.5f} s, follows the frame rate: {}", original,
                bool(REXCVAR_GET(havok_step_fix)));
  }
  float step = original;
  if (REXCVAR_GET(havok_step_fix) && REXCVAR_GET(fps_unlock)) {
    if (dt > 1.0 / 400.0 && dt <= 1.0 / 60.0 + 0.0005) {
      step = float(dt);  // 60 fps and above: one step per frame
    } else if (dt > 1.0 / 60.0 && dt <= 1.0 / 30.0 + 0.001) {
      step = float(dt * 0.5);  // 30 to 60 fps: two steps per frame
    }
  }
  StoreF(base, kHavokStep, step);
}

}  // namespace

float CurrentFps() { return g_fps.load(std::memory_order_relaxed); }  // FPS counter (saintsrow_app.h)

REX_EXTERN(__imp__sub_82201668);
REX_EXTERN(sub_82201668) {  // per-frame update: stores the frame time pair
  __imp__sub_82201668(ctx, base);
  Unlock(base, 0x8208A064);
}

REX_EXTERN(__imp__sub_82370A68);
REX_EXTERN(sub_82370A68) {  // after loading: stores the frame time pair
  __imp__sub_82370A68(ctx, base);
  Unlock(base, 0x8202073C);
}

REX_EXTERN(__imp__sub_8262FFE0);
REX_EXTERN(sub_8262FFE0) {  // per-frame render entry
  __imp__sub_8262FFE0(ctx, base);
  PaceFrame();
  HavokStep(base);
  PollShadowHotkey(base);
  OptionsMenuPoll(base);
  EnforceGameSettings(base);
  RenderDocPoll();
  FileReadStatsPoll();
  ProfilerPoll();
}
