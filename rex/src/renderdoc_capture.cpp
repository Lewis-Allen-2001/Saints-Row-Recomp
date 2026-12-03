// renderdoc_capture.cpp - F9: capture whole game frames in RenderDoc (only when the game was launched from RenderDoc).
//
// RenderDoc's own F12 captures from one window present to the next, but the window presents more often than the game
// draws, so a capture can hold only the final copy to the screen (R43: 1 draw). F9 asks RenderDoc (its in-app API,
// renderdoc_app.h: RENDERDOC_GetAPI, table entries 19 StartFrameCapture / 21 EndFrameCapture) to record from the end
// of one game frame to the end of the third one after it; the GPU works a little behind the game, so this always
// holds at least one complete game frame.

#include <rex/logging.h>

#include <cstdint>

extern "C" {
__declspec(dllimport) void* __stdcall GetModuleHandleA(const char*);
__declspec(dllimport) void* __stdcall GetProcAddress(void*, const char*);
__declspec(dllimport) short __stdcall GetAsyncKeyState(int);
}

namespace {
using GetApiFn = int(__cdecl*)(int version, void** api);
using FrameFn = uint32_t(__cdecl*)(void* device, void* window);

void** g_api = nullptr;  // RENDERDOC_API_1_0_0 function table
bool g_looked = false, g_key_was_down = false;
int g_frames_left = -1;  // frames until EndFrameCapture; -1 = not capturing

void** Api() {
  if (g_looked) return g_api;
  g_looked = true;
  void* dll = GetModuleHandleA("renderdoc.dll");  // present only when launched from RenderDoc
  if (!dll) return nullptr;
  auto get = reinterpret_cast<GetApiFn>(GetProcAddress(dll, "RENDERDOC_GetAPI"));
  void* api = nullptr;
  if (get && get(10000 /* eRENDERDOC_API_Version_1_0_0 */, &api) == 1) g_api = static_cast<void**>(api);
  REXLOG_INFO("[saintsrow] RenderDoc {}: F9 captures whole game frames", g_api ? "found" : "API not available");
  return g_api;
}
}  // namespace

// Every game frame end (frame_rate.cpp).
void RenderDocPoll() {
  const bool down = (GetAsyncKeyState(0x78 /* F9 */) & 0x8000) != 0;
  const bool pressed = down && !g_key_was_down;
  g_key_was_down = down;
  if (g_frames_left > 0 && --g_frames_left == 0) {
    const uint32_t ok = reinterpret_cast<FrameFn>(g_api[21])(nullptr, nullptr);
    REXLOG_INFO("[saintsrow] RenderDoc capture {}", ok ? "saved" : "FAILED");
    g_frames_left = -1;
    return;
  }
  if (!pressed || g_frames_left > 0 || !Api()) return;
  reinterpret_cast<void(__cdecl*)(void*, void*)>(g_api[19])(nullptr, nullptr);
  g_frames_left = 3;
  REXLOG_INFO("[saintsrow] RenderDoc capture started (3 game frames)");
}
