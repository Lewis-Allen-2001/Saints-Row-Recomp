// kbm_layout.cpp - keyboard / mouse layout that changes with the game's context (R57, user: "copy Saints Reborn's
// layout").
//
// Layout and game-state facts from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md), project/src/
// kbm.cpp; our own implementation. The SDK's fixed key bindings can't change with context (W moves on foot but
// accelerates in a car), so they are cleared and the keys are merged into the controller state the game reads:
// sub_827166D0 = XInputGetState(user r3, state r4) -> XamInputGetState. The mouse camera stays in mouse_camera.cpp.
//
// Everywhere: Esc = Start (B in the front end and in the pause menu, after the opening press is released), M = Start,
// Tab = Back, Enter = A, Backspace = B, arrow keys = D-pad, A / D = left stick left / right.
// Front end: X = X, Y = Y, Q / E = LT / RT (tabs).
// Pause menu: W / S = left stick up / down, left click = A, Y = Y, X = X, Q / E = LT / RT.
// Character creator: W / S = D-pad up / down, left click = A, right click or Tab = B, Y = Y, X = X (randomise),
//   Q / E = LT / RT.
// Cutscene: left / right click = Y (skip), left click also A.
// On foot: W / S = left stick, left click = RT (fire), right click = LT, Space = X (jump), Shift = RB (sprint),
//   R = A (reload / pick up), F = LB (kick), C = left stick click (crouch), Q = B, E = Y (enter vehicle / action),
//   middle click or V = right stick click.
// In a vehicle: W = A (accelerate), S = X (brake / reverse), Space = LT (handbrake), Shift = right stick click (nitrous), Ctrl = left stick click (hydraulics), Z = LB (look left), C = RB (look right), X = both (look back),
//   left click = RT, Q = B, E = Y (exit), middle click or V = right stick click.
// Not ported (they need more of Saints Reborn's game hooks): number keys picking weapon slots, the mouse-pointed
// weapon wheel, the mouse on the pause map, the taxi / subway map controls.

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <algorithm>
#include <cstdint>
#include <string>

extern "C" {
__declspec(dllimport) short __stdcall GetAsyncKeyState(int);
__declspec(dllimport) void* __stdcall GetForegroundWindow();
__declspec(dllimport) unsigned long __stdcall GetWindowThreadProcessId(void*, unsigned long*);
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
}

REXCVAR_DEFINE_STRING(kbm_layout, "reborn", "Saints Row",
                      "Keyboard / mouse layout: reborn (changes with on foot / vehicle / menus, as Saints Reborn) or "
                      "classic (the earlier fixed SDK bindings)");

bool KbmRebornLayout() { return REXCVAR_GET(kbm_layout) != "classic"; }

namespace {
// XINPUT_GAMEPAD button bits.
constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008, kStart = 0x0010,
                   kBack = 0x0020, kLThumb = 0x0040, kRThumb = 0x0080, kLB = 0x0100, kRB = 0x0200, kA = 0x1000,
                   kB = 0x2000, kX = 0x4000, kY = 0x8000;
// Windows virtual keys.
constexpr int kVkLButton = 0x01, kVkRButton = 0x02, kVkMButton = 0x04, kVkBack = 0x08, kVkTab = 0x09,
              kVkReturn = 0x0D, kVkShift = 0x10, kVkControl = 0x11, kVkEscape = 0x1B, kVkSpace = 0x20,
              kVkLeftArrow = 0x25, kVkUpArrow = 0x26, kVkRightArrow = 0x27, kVkDownArrow = 0x28;

// Game state (addresses from Saints Reborn).
constexpr uint32_t kPlayer = 0x8309ABEC;        // player object, 0 in the front end
constexpr uint32_t kActiveScreen = 0x839E0DF8;  // active menu screen
constexpr uint32_t kPauseScreen = 0x82FFB84C, kCreatorScreen = 0x82FFB7BC;
constexpr uint32_t kCreatorFlag = 0x827B04D4;   // 1 only in the character creator
constexpr uint32_t kCutscene = 0x8370D991, kScriptedCutscene = 0x8370D990;
constexpr uint32_t kObjects = 0x830866C8;       // object table: entry i at +12 + 16 i

bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

bool GameHasFocus() {
  void* w = GetForegroundWindow();
  unsigned long pid = 0;
  return w && GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId();
}

bool PlayerInVehicle(uint8_t* base) {
  const uint32_t player = REX_LOAD_U32(kPlayer);
  if (!player || REX_LOAD_U32(player + 3456) != 0) return false;
  const uint32_t handle = REX_LOAD_U32(player + 2496);
  if (!handle) return false;
  if (base[player + 2569] & 0x10) return false;  // getting in / out counts as on foot
  const uint32_t state = REX_LOAD_U32(player + 508);
  if (state == 9 || state == 12) return false;
  const uint32_t index = handle & 0xFFFF;
  if (index >= 4096) return false;
  const uint32_t object = REX_LOAD_U32(kObjects + 12 + index * 16);
  return object && REX_LOAD_U32(object + 68) == handle && REX_LOAD_U32(object + 72) == 5;  // a live vehicle
}

struct Pad {
  uint16_t buttons = 0;
  uint8_t lt = 0, rt = 0;
  int lx = 0, ly = 0;
};

enum class Context { kFrontEnd, kPause, kCreator, kCutscene, kOnFoot, kVehicle };

Context CurrentContext(uint8_t* base) {
  if (REX_LOAD_U32(kPlayer) == 0) return Context::kFrontEnd;
  const uint32_t screen = REX_LOAD_U32(kActiveScreen);
  if (REX_LOAD_U32(kCreatorFlag) == 1 || screen == kCreatorScreen) return Context::kCreator;
  if (screen == kPauseScreen) return Context::kPause;
  if (base[kCutscene] || base[kScriptedCutscene]) return Context::kCutscene;
  return PlayerInVehicle(base) ? Context::kVehicle : Context::kOnFoot;
}

const char* Name(Context c) {
  switch (c) {
    case Context::kFrontEnd: return "front end";
    case Context::kPause: return "pause menu";
    case Context::kCreator: return "character creator";
    case Context::kCutscene: return "cutscene";
    case Context::kOnFoot: return "on foot";
    case Context::kVehicle: return "vehicle";
  }
  return "?";
}

Context g_last_context = Context::kFrontEnd;
bool g_esc_blocked = false;  // Esc held across a context change: ignored until released

Pad ReadKeys(Context c) {
  Pad p;
  auto press = [&](bool down, uint16_t button) {
    if (down) p.buttons |= button;
  };
  const bool esc = Down(kVkEscape) && !g_esc_blocked;
  const bool esc_is_b = c == Context::kFrontEnd || c == Context::kPause;

  // Everywhere.
  press((esc && !esc_is_b) || Down('M'), kStart);
  press(Down(kVkTab), kBack);
  press(Down(kVkReturn), kA);
  press(Down(kVkBack) || (esc && esc_is_b), kB);
  press(Down(kVkUpArrow), kUp);
  press(Down(kVkDownArrow), kDown);
  press(Down(kVkLeftArrow), kLeft);
  press(Down(kVkRightArrow), kRight);
  p.lx = ((Down('D') ? 1 : 0) - (Down('A') ? 1 : 0)) * 32767;
  const int w_s = (Down('W') ? 1 : 0) - (Down('S') ? 1 : 0);

  switch (c) {
    case Context::kFrontEnd:
      press(Down('X'), kX);
      press(Down('Y'), kY);
      if (Down('Q')) p.lt = 0xFF;
      if (Down('E')) p.rt = 0xFF;
      break;
    case Context::kPause:
      p.ly = w_s * 32767;
      press(Down(kVkLButton), kA);
      press(Down('Y'), kY);
      press(Down('X'), kX);
      if (Down('Q')) p.lt = 0xFF;
      if (Down('E')) p.rt = 0xFF;
      break;
    case Context::kCreator:
      press(Down('W'), kUp);
      press(Down('S'), kDown);
      press(Down(kVkLButton), kA);
      press(Down(kVkRButton) || Down(kVkTab), kB);
      p.buttons &= uint16_t(~kBack);
      press(Down('Y'), kY);
      press(Down('X'), kX);
      if (Down('Q')) p.lt = 0xFF;
      if (Down('E')) p.rt = 0xFF;
      break;
    case Context::kCutscene:
      // A click skips: Y, or A in some scenes.
      press(Down(kVkLButton) || Down(kVkRButton), kY);
      press(Down(kVkLButton), kA);
      break;
    case Context::kOnFoot:
    case Context::kVehicle:
      press(Down('Q'), kB);
      press(Down('E'), kY);
      if (Down(kVkLButton)) p.rt = 0xFF;
      press(Down(kVkMButton) || Down('V'), kRThumb);
      if (c == Context::kVehicle) {
        press(Down('W'), kA);                       // accelerate
        press(Down('S'), kX);                       // brake / reverse
        if (Down(kVkSpace)) p.lt = 0xFF;            // handbrake
        press(Down(kVkShift), kRThumb);             // nitrous
        press(Down(kVkControl), kLThumb);           // hydraulics
        press(Down('Z') || Down('X'), kLB);         // look left (both = look back)
        press(Down('C') || Down('X'), kRB);         // look right
      } else {
        p.ly = w_s * 32767;
        if (Down(kVkRButton)) p.lt = 0xFF;          // secondary attack / aim
        press(Down(kVkSpace), kX);                  // jump
        press(Down(kVkShift), kRB);                 // sprint
        press(Down('R'), kA);                       // reload / pick up weapon
        press(Down('F'), kLB);                      // kick
        press(Down('C'), kLThumb);                  // crouch
      }
      break;
  }
  return p;
}

int16_t Load16(uint8_t* base, uint32_t a) { return int16_t(uint16_t(base[a] << 8 | base[a + 1])); }
void Store16(uint8_t* base, uint32_t a, uint16_t v) {
  base[a] = uint8_t(v >> 8);
  base[a + 1] = uint8_t(v);
}
}  // namespace

REX_EXTERN(__imp__sub_827166D0);
REX_EXTERN(sub_827166D0) {  // XInputGetState(user r3, XINPUT_STATE* r4) -> result r3
  const uint32_t user = ctx.r3.u32, state = ctx.r4.u32;
  __imp__sub_827166D0(ctx, base);
  if (!KbmRebornLayout() || ctx.r3.u32 != 0 || !state || (user & 0xFF) != 0) return;
  const Context c = CurrentContext(base);
  if (c != g_last_context) {
    g_esc_blocked = Down(kVkEscape);
    static int logged = 0;
    if (logged++ < 100) REXLOG_INFO("[saintsrow] keyboard layout: {}", Name(c));
    g_last_context = c;
  }
  if (!Down(kVkEscape)) g_esc_blocked = false;
  if (!GameHasFocus()) return;
  const Pad k = ReadKeys(c);
  // Games skip a state whose packet number didn't change: advance it whenever the keyboard part changes.
  static Pad last;
  static uint32_t packet_extra = 0;
  if (k.buttons != last.buttons || k.lt != last.lt || k.rt != last.rt || k.lx != last.lx || k.ly != last.ly) {
    ++packet_extra;
    last = k;
  }
  if (packet_extra) REX_STORE_U32(state, REX_LOAD_U32(state) + packet_extra);
  // XINPUT_STATE (big-endian): packet +0, buttons +4, LT +6, RT +7, LX +8, LY +10, RX +12, RY +14.
  const uint32_t pad = state + 4;
  Store16(base, pad, uint16_t(uint16_t(Load16(base, pad)) | k.buttons));
  base[pad + 2] = std::max(base[pad + 2], k.lt);
  base[pad + 3] = std::max(base[pad + 3], k.rt);
  if (k.lx) Store16(base, pad + 4, uint16_t(int16_t(std::clamp(k.lx, -32767, 32767))));
  if (k.ly) Store16(base, pad + 6, uint16_t(int16_t(std::clamp(k.ly, -32767, 32767))));
}
