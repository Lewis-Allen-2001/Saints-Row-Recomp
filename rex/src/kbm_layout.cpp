// kbm_layout.cpp - keyboard / mouse layout that changes with the game's context (R57, user: "copy Saints Reborn's
// layout").
//
// Layout and game-state facts from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md), project/src/
// kbm.cpp; our own implementation. The SDK's fixed key bindings can't change with context (W moves on foot but
// accelerates in a car), so they are cleared and the keys are merged into the controller state the game reads:
// sub_827166D0 = XInputGetState(user r3, state r4) -> XamInputGetState. The mouse camera stays in mouse_camera.cpp.
//
// Everywhere: Esc = Start (B in the front end and in the pause menu, after the opening press is released), M = Start,
// Enter = A, Backspace = B, arrow keys = D-pad, A / D = left stick left / right. Tab = map: Start in play (the map is
// the pause menu's first page - Saints Row 1 has no map button; Back does nothing), B in the pause menu (closes it).
// Front end: X = X, Y = Y, Q / E = LT / RT (tabs).
// Pause menu: W / S = left stick up / down, the mouse pans the map (left stick), left click = A, Y = Y, X = X,
//   Q / E = LT / RT.
// Character creator: W / S = D-pad up / down, left click = A, right click or Tab = B, Y = Y, X = X (randomise),
//   Q / E = LT / RT.
// Cutscene: left / right click = Y (skip), left click also A.
// On foot: W / S = left stick, left click = RT (fire), right click = LT, Space = X (jump), Shift = RB (sprint),
//   R = A (reload / pick up), F = LB (kick), C = left stick click (crouch), Q = B, E = Y (enter vehicle / action),
//   middle click or V = right stick click.
// In a vehicle: W = A (accelerate), S = X (brake / reverse), Space = LT (handbrake), Shift = right stick click (nitrous), Ctrl = left stick click (hydraulics), Z = LB (look left), C = RB (look right), X = both (look back),
//   left click = RT, Q = B, E = Y (exit), middle click or V = right stick click.
// On foot / in a vehicle: hold Q = weapon wheel (B), pointed with the mouse; 1-7 pick a weapon slot directly
//   (1 melee / fists, 2 pistol, 3 SMG, 4 shotgun, 5 rifle, 6 launcher, 7 thrown).
// Pause map and the maps opened in a vehicle (taxi, subway: Context::kMap): WASD / mouse move, the mouse wheel zooms.

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/logging.h>

#include <rex/hook.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

extern "C" {
__declspec(dllimport) short __stdcall GetAsyncKeyState(int);
__declspec(dllimport) void* __stdcall GetForegroundWindow();
__declspec(dllimport) unsigned long __stdcall GetWindowThreadProcessId(void*, unsigned long*);
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
}

void MouseReadDelta(double& dx, double& dy);  // mouse_camera.cpp
int64_t CameraIdleMs();                       // mouse_camera.cpp
int64_t MouseIdleMs();                        // mouse_camera.cpp
void KbmGlyphsNoteInput(uint8_t* base, bool controller_used, bool kbm_used, int context);  // kbm_glyphs.cpp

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

// kMap (R59): a screen opened while sitting in a vehicle - the map from Tab / Start there isn't the pause screen
// (0x82FFB84C), so the vehicle keys stayed on (W = A picked a waypoint). Saints Reborn's test: in a vehicle, a game
// screen up (0x839E0DF8, 0x839E0FB0, 0x82FFE434 or 0x82FFE43C set), the gameplay camera idle > 200 ms (paused), no
// cutscene. It gets the pause menu's controls.
enum class Context { kFrontEnd, kPause, kCreator, kCutscene, kOnFoot, kVehicle, kMap };

bool AnyScreenUp(uint8_t* base) {
  return REX_LOAD_U32(0x839E0DF8) != 0 || REX_LOAD_U32(0x839E0FB0) != 0 || REX_LOAD_U32(0x82FFE434) != 0 ||
         REX_LOAD_U32(0x82FFE43C) != 0;
}

Context CurrentContext(uint8_t* base) {
  if (REX_LOAD_U32(kPlayer) == 0) return Context::kFrontEnd;
  const uint32_t screen = REX_LOAD_U32(kActiveScreen);
  if (REX_LOAD_U32(kCreatorFlag) == 1 || screen == kCreatorScreen) return Context::kCreator;
  if (screen == kPauseScreen) return Context::kPause;
  if (base[kCutscene] || base[kScriptedCutscene]) return Context::kCutscene;
  // R62: the pause menu's own screen is only active on its first page - its tabs and sub-menus (options, stats...)
  // put other screens up, and the keys fell back to the on-foot ones (LT / RT prompts, Q opening the weapon wheel).
  // A game screen up while the gameplay camera is idle (or the game's paused flag is set) is a menu.
  const bool menu_up = AnyScreenUp(base) && (CameraIdleMs() > 200 || REX_LOAD_U32(0x8370DAE4) != 0);
  if (!PlayerInVehicle(base)) return menu_up ? Context::kPause : Context::kOnFoot;
  return menu_up ? Context::kMap : Context::kVehicle;
}

const char* Name(Context c) {
  switch (c) {
    case Context::kFrontEnd: return "front end";
    case Context::kPause: return "pause menu";
    case Context::kCreator: return "character creator";
    case Context::kCutscene: return "cutscene";
    case Context::kOnFoot: return "on foot";
    case Context::kVehicle: return "vehicle";
    case Context::kMap: return "map (in a vehicle)";
  }
  return "?";
}

Context g_last_context = Context::kFrontEnd;
bool g_esc_blocked = false;  // Esc held across a context change: ignored until released
bool g_tab_blocked = false;  // the same for Tab (it opens and closes the map)

Pad ReadKeys(Context c) {
  Pad p;
  auto press = [&](bool down, uint16_t button) {
    if (down) p.buttons |= button;
  };
  const bool esc = Down(kVkEscape) && !g_esc_blocked;
  const bool menu = c == Context::kPause || c == Context::kMap;
  const bool esc_is_b = c == Context::kFrontEnd || menu;

  // Everywhere.
  const bool in_play = c == Context::kOnFoot || c == Context::kVehicle;
  press((esc && !esc_is_b) || Down('M') || (Down(kVkTab) && in_play && !g_tab_blocked), kStart);
  press(Down(kVkTab) && c == Context::kFrontEnd, kBack);
  press(Down(kVkReturn), kA);
  press(Down(kVkBack) || (esc && esc_is_b) || (Down(kVkTab) && menu && !g_tab_blocked), kB);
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
    case Context::kMap:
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

// ---- The mouse in the weapon wheel and on the pause map (R58). ----
std::atomic<bool> g_radial_held{false};  // Q held in play: the wheel uses the mouse
std::atomic<bool> g_map_mouse{false};    // pause menu: the mouse pans the map
std::atomic<bool> g_radial_kbm{false};   // the wheel was opened with Q (set by its open hook)
int g_last_rx = 0, g_last_ry = 0;
double g_radial_x = 0, g_radial_y = 0;   // pointer, in mouse counts, within kRadialRadius
bool g_radial_was_held = false;
double g_vx = 0, g_vy = 0;               // smoothed mouse speed for the map
// Mouse wheel (R60; from the window's OnMouseWheel): the map zooms with the right stick (up = in). A notch is a
// moment, the controller is sampled, so the stick stays pushed for 90 ms.
std::atomic<int> g_wheel{0};
std::atomic<int64_t> g_wheel_until_ms{0};
int64_t SteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
std::chrono::steady_clock::time_point g_last_poll = std::chrono::steady_clock::now();

void MouseForMenus(Context c, Pad& k, int& rx, int& ry) {
  const auto now = std::chrono::steady_clock::now();
  const double dt = std::clamp(std::chrono::duration<double>(now - g_last_poll).count(), 0.001, 0.1);
  g_last_poll = now;
  if (g_radial_held.load()) {
    // Weapon wheel: the pointer goes out on the right stick; the wheel's update reads it in the left stick's place
    // (sub_8229DFB0 hook), so WASD still moves the player.
    double dx, dy;
    MouseReadDelta(dx, dy);
    if (!g_radial_was_held) g_radial_x = g_radial_y = 0;
    g_radial_was_held = true;
    g_radial_x += dx;
    g_radial_y += dy;
    constexpr double kRadialRadius = 120.0;
    const double len = std::hypot(g_radial_x, g_radial_y);
    if (len > kRadialRadius) {
      g_radial_x *= kRadialRadius / len;
      g_radial_y *= kRadialRadius / len;
    }
    if (len > 25.0) {
      rx = int(g_radial_x / len * 32767.0);
      ry = int(-g_radial_y / len * 32767.0);
    }
    return;
  }
  g_radial_was_held = false;
  if ((c == Context::kPause || c == Context::kMap) && g_map_mouse.load()) {
    // Pause map: it pans with the left stick; mouse speed becomes stick deflection (WASD wins on its axis).
    double dx, dy;
    MouseReadDelta(dx, dy);
    const double a = 1.0 - std::exp(-dt / 0.03);
    g_vx += (dx / dt - g_vx) * a;
    g_vy += (dy / dt - g_vy) * a;
    auto to_stick = [](double v) -> int {
      const double speed = std::fabs(v);
      if (speed < 8.0) return 0;
      constexpr double kDeadZone = 8700.0;
      const double m = kDeadZone + (32767.0 - kDeadZone) * std::min(1.0, speed / 800.0);
      return int(v < 0 ? -m : m);
    };
    if (!k.lx) k.lx = to_stick(g_vx);
    if (!k.ly) k.ly = to_stick(-g_vy);
    if (SteadyMs() < g_wheel_until_ms.load()) ry = g_wheel.load() * 32767;
  } else {
    g_vx = g_vy = 0;
  }
}

// ---- 1-7: weapon slots without the wheel (R58). The wheel's slots are 10 words at 0x82FFE658, filled from the
// player's inventory by sub_8229CD70 (0 fists, 1 melee, 2 pistol, 3 SMG, 4 shotgun, 5 rifle, 6 launcher, 7 thrown).
// Closing the wheel (sub_8229DD58) equips the slot whose index is at 0x8370DE98 unless 0x8370DE69 (cancelled) is set
// or an item is chosen at 0x82FFE654. A key fills those like the wheel and runs the close, without its unpause
// (flag 0x8370DED5 = 0). Run after the player controls (sub_8216A038), on the game thread. ----
std::atomic<int> g_weapon_key{0};
bool g_weapon_down[8] = {};

void WeaponKeys(Context c) {
  const bool can_pick = (c == Context::kOnFoot || c == Context::kVehicle) && !Down('Q');
  for (int i = 1; i <= 7; ++i) {
    const bool d = Down('0' + i);
    if (d && !g_weapon_down[i] && can_pick) g_weapon_key.store(i);
    g_weapon_down[i] = d;
  }
}

constexpr uint32_t kPauseOnWeaponSwitch = 0x8370DED5;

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
    g_tab_blocked = Down(kVkTab);
    static int logged = 0;
    if (logged++ < 100) REXLOG_INFO("[saintsrow] keyboard layout: {}", Name(c));
    g_last_context = c;
  }
  if (!Down(kVkEscape)) g_esc_blocked = false;
  if (!Down(kVkTab)) g_tab_blocked = false;
  const bool focus = GameHasFocus();
  const bool in_play = c == Context::kOnFoot || c == Context::kVehicle;
  g_radial_held.store(focus && in_play && Down('Q'));
  g_map_mouse.store(focus && (c == Context::kPause || c == Context::kMap));
  if (!focus) return;
  Pad k = ReadKeys(c);
  int rx = 0, ry = 0;
  MouseForMenus(c, k, rx, ry);
  WeaponKeys(c);
  // Games skip a state whose packet number didn't change: advance it whenever the keyboard part changes.
  static Pad last;
  static uint32_t packet_extra = 0;
  if (k.buttons != last.buttons || k.lt != last.lt || k.rt != last.rt || k.lx != last.lx || k.ly != last.ly ||
      rx != g_last_rx || ry != g_last_ry) {
    g_last_rx = rx;
    g_last_ry = ry;
    ++packet_extra;
    last = k;
  }
  if (packet_extra) REX_STORE_U32(state, REX_LOAD_U32(state) + packet_extra);
  // XINPUT_STATE (big-endian): packet +0, buttons +4, LT +6, RT +7, LX +8, LY +10, RX +12, RY +14.
  const uint32_t pad = state + 4;
  {  // Button prompts (kbm_glyphs.cpp) follow the device used last, with the keys of this context.
    auto stick = [&](uint32_t a) { const int v = Load16(base, a); return v > 9000 || v < -9000; };
    const bool controller_used = Load16(base, pad) != 0 || base[pad + 2] > 40 || base[pad + 3] > 40 ||
                                 stick(pad + 4) || stick(pad + 6) || stick(pad + 8) || stick(pad + 10);
    const bool kbm_used = k.buttons || k.lt || k.rt || k.lx || k.ly || rx || ry || Down(kVkLButton) ||
                          Down(kVkRButton) || MouseIdleMs() < 150;
    const int glyph_context = c == Context::kCreator   ? 3
                              : c == Context::kVehicle ? 2
                              : c == Context::kOnFoot  ? 1
                                                       : 0;  // front end, pause, maps, cutscenes: menus
    KbmGlyphsNoteInput(base, controller_used, kbm_used, glyph_context);
  }
  Store16(base, pad, uint16_t(uint16_t(Load16(base, pad)) | k.buttons));
  base[pad + 2] = std::max(base[pad + 2], k.lt);
  base[pad + 3] = std::max(base[pad + 3], k.rt);
  if (k.lx) Store16(base, pad + 4, uint16_t(int16_t(std::clamp(k.lx, -32767, 32767))));
  if (k.ly) Store16(base, pad + 6, uint16_t(int16_t(std::clamp(k.ly, -32767, 32767))));
  if (rx) Store16(base, pad + 8, uint16_t(int16_t(rx)));
  if (ry) Store16(base, pad + 10, uint16_t(int16_t(ry)));
}

bool KbmRadialActive() { return g_radial_kbm.load(); }

void KbmAddMouseWheel(int delta) {
  if (!delta) return;
  g_wheel.store(delta > 0 ? 1 : -1);
  g_wheel_until_ms.store(SteadyMs() + 90);
}
bool KbmMouseTaken() { return g_radial_held.load() || g_map_mouse.load(); }

// ---- Weapon wheel opened with Q (R58; facts from Saints Reborn). The wheel is a screen: open sub_8229DA78,
// update sub_8229DFB0, close sub_8229DD58. Open pauses the game and close unpauses it only when
// "pause_on_weapon_switch" (0x8370DED5) is set; the player controls do nothing while paused, so with Q the flag reads
// 0 for open and close (the same decision for both, so the pause count stays balanced). The update reads the left
// stick; for Q the right stick (the mouse pointer) is put in its place: the stick block at 0x83710690 holds two floats
// per stick (+0 / +4 left, +40 / +44 right) and "centred" bytes (+36 / +37, +76 / +77). ----
REX_EXTERN(__imp__sub_8229DA78);
REX_EXTERN(sub_8229DA78) {
  g_radial_kbm.store(KbmRebornLayout() && g_radial_held.load());
  if (!g_radial_kbm.load()) {
    __imp__sub_8229DA78(ctx, base);
    return;
  }
  const uint8_t pause = base[kPauseOnWeaponSwitch];
  base[kPauseOnWeaponSwitch] = 0;
  __imp__sub_8229DA78(ctx, base);
  base[kPauseOnWeaponSwitch] = pause;
}

REX_EXTERN(__imp__sub_8229DD58);
REX_EXTERN(sub_8229DD58) {
  const bool kbm = g_radial_kbm.exchange(false);
  if (!kbm) {
    __imp__sub_8229DD58(ctx, base);
    return;
  }
  const uint8_t pause = base[kPauseOnWeaponSwitch];
  base[kPauseOnWeaponSwitch] = 0;
  __imp__sub_8229DD58(ctx, base);
  base[kPauseOnWeaponSwitch] = pause;
}

REX_EXTERN(__imp__sub_8229DFB0);
REX_EXTERN(sub_8229DFB0) {
  if (!g_radial_kbm.load()) {
    __imp__sub_8229DFB0(ctx, base);
    return;
  }
  constexpr uint32_t kSticks = 0x83710690;
  uint8_t saved[80];
  std::memcpy(saved, base + kSticks, sizeof(saved));
  std::memcpy(base + kSticks, saved + 40, 8);
  base[kSticks + 36] = saved[76];
  base[kSticks + 37] = saved[77];
  __imp__sub_8229DFB0(ctx, base);
  std::memcpy(base + kSticks, saved, 8);
  base[kSticks + 36] = saved[36];
  base[kSticks + 37] = saved[37];
}

REX_EXTERN(__imp__sub_8229CD70);
REX_EXTERN(__imp__sub_8216A038);
REX_EXTERN(sub_8216A038) {  // player controls, once per frame
  __imp__sub_8216A038(ctx, base);
  const int key = g_weapon_key.exchange(0);
  if (!key || !KbmRebornLayout()) return;
  constexpr uint32_t kSlots = 0x82FFE658;
  const uint32_t player = REX_LOAD_U32(kPlayer);
  if (!player || REX_LOAD_U32(0x8370DAE4) != 0) return;  // no player / game paused
  rex::CallFrame frame(ctx);
  __imp__sub_8229CD70(frame.ctx, base);  // fill the slots from the inventory
  int slot = key;
  if (key == 1) {  // melee; fists when there is none or it is already in hand
    const uint32_t melee = REX_LOAD_U32(kSlots + 4);
    slot = (melee == 0 || melee == REX_LOAD_U32(player + 3548)) ? 0 : 1;
  }
  if (REX_LOAD_U32(kSlots + slot * 4) == 0) return;  // nothing in that slot
  REX_STORE_U32(0x82FFE654, 0);
  base[0x8370DE69] = 0;
  REX_STORE_U32(0x8370DE98, uint32_t(slot));
  const uint8_t pause = base[kPauseOnWeaponSwitch];
  base[kPauseOnWeaponSwitch] = 0;
  rex::CallFrame close(ctx);
  __imp__sub_8229DD58(close.ctx, base);
  base[kPauseOnWeaponSwitch] = pause;
}
