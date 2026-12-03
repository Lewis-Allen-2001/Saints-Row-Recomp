// options_menu.cpp - PC settings as rows in the game's own OPTIONS > DISPLAY menu (2026-12-02, user request: "the
// same as Saints Reborn").
//
// Facts from Saints Reborn by Whompay (Apache 2.0, see THIRD_PARTY_NOTICES.md); our own implementation.
//  - sub_8228BAB0(label r3, item r4, type r5, r6, r7, r8) adds a row to the current list menu. The Display list adds
//    "Mini Map View" with the selector object at 0x8282B16C (vtable 0x82068024). Right after that row we add ours,
//    each a selector of our own in guest memory: +0 vtable, +16 + 4i choice text, +272 + 4i choice id (-1),
//    +528 + 4i choice colour (the game's default colour word at 0x82816CF0), +784 choice count, +788 chosen,
//    byte +792 = 1. Texts are UTF-16 big-endian, 0-terminated.
//  - The Display screen's input sub_82347BD0 is written for exactly 5 rows (cursor u32 at 0x8370EB28 wraps at 5,
//    rows 0-3 have left / right, row 4 is Restore to Defaults). Ours are rows 4 .. 3 + N, Restore moves to 4 + N:
//    on our rows left (input 39) / right (40) call the selector's own routines sub_82292CC8 / sub_82292D68 (as Mini
//    Map View does), and the game handles up / down / back with a cursor it otherwise ignores (9: 8 back = up,
//    0 = down). sub_82288750 = input allowed, sub_8216ED48(n) = input n pressed.
//  - sub_82347248 draws the help text for the highlighted row (menu u32 at 0x8370DDC4, highlighted row u16 at +62):
//    it is told Restore is row 4 and our rows are row 3 (Mini Map View's help).
//  - Each frame a row whose chosen value changed is applied and saved to saintsrow_options.txt.

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

REXCVAR_DECLARE(std::string, shadows);   // startup_settings.cpp
REXCVAR_DECLARE(int32_t, fps_limit);     // frame_rate.cpp
REXCVAR_DECLARE(int32_t, mouse_sensitivity);  // mouse_camera.cpp
REXCVAR_DECLARE(bool, aim_assist);       // startup_settings.cpp
REXCVAR_DECLARE(bool, show_fps);         // startup_settings.cpp
REXCVAR_DECLARE(bool, depth_of_field);   // startup_settings.cpp

void SetGameShadows(uint8_t* base, const std::string& name);  // startup_settings.cpp
void SaveGameOptions();                                        // startup_settings.cpp: saintsrow_options.txt
void SetGameAimAssist(uint8_t* base, bool on);                 // startup_settings.cpp
void SetWindowFullscreen(bool fullscreen);                     // saintsrow_app.h (runs on the window's thread)
struct AspectChoice {
  const char* name;
  int x, y;
};
extern const AspectChoice kAspectChoices[];              // aspect_ratio.cpp
extern const int kAspectChoiceCount;                     // aspect_ratio.cpp
int AspectChoiceIndex(const std::string& name);          // aspect_ratio.cpp
REXCVAR_DECLARE(std::string, aspect_ratio);              // aspect_ratio.cpp

namespace {

constexpr uint32_t kMiniMapItem = 0x8282B16C, kSelectorVtable = 0x82068024, kChoiceColour = 0x82816CF0;
constexpr uint32_t kDisplayCursor = 0x8370EB28, kMenuPointer = 0x8370DDC4;
// OPTIONS > CONTROLS: the list's highlighted-row number (+62) counts 2 rows this version never shows: Crouch Toggle
// (7th on screen) is 8, the game's own Restore to Defaults is 9 (the handler's "row 9" special case), ours (added after
// the whole builder sub_82345E38) start at 10. Found 2026-12-03: with 8 here our row reacted on Crouch Toggle.
constexpr int kControlsFirstRow = 10;
constexpr uint32_t kInputLeft = 39, kInputRight = 40;
constexpr uint32_t kItemBytes = 1024, kRowBytes = 2048;

uint8_t* Host(uint8_t* base, uint32_t a) { return base + a + REX_PHYS_HOST_OFFSET(a); }

enum class Screen { kDisplay, kControls };

struct Row {
  Screen screen;
  std::string label;
  std::vector<std::string> choices;
  std::function<int()> current;              // index of the value in effect
  std::function<void(uint8_t*, int)> apply;  // set it
  uint32_t item = 0, label_text = 0;
  std::vector<uint32_t> choice_text;
  int applied = -1;
  bool shown = false;  // its selector has been filled (BuildItem) - before that its memory means nothing
};

constexpr int kFpsValues[] = {30, 60, 90, 120, 144, 0};
constexpr int kSensitivities[] = {25, 50, 75, 100, 125, 150, 200, 250, 300, 400};  // percent

bool FlagOn(const char* name) { return rex::cvar::GetFlagByName(name) == "true"; }

std::vector<Row>& Rows() {
  static std::vector<Row> rows = [] {
    std::vector<Row> r;
    r.push_back({Screen::kDisplay, "Shadows",
                 {"Off", "Low", "High"},
                 [] {
                   const std::string s = REXCVAR_GET(shadows);
                   return s == "off" ? 0 : s == "low" ? 1 : 2;
                 },
                 [](uint8_t* base, int c) {
                   static const char* kNames[] = {"off", "low", "high"};
                   SetGameShadows(base, kNames[c]);
                 }});
    r.push_back({Screen::kDisplay, "Frame Rate Limit",
                 {"30", "60", "90", "120", "144", "Unlimited"},
                 [] {
                   const int32_t v = REXCVAR_GET(fps_limit);
                   for (int i = 0; i < 6; ++i)
                     if (kFpsValues[i] == v) return i;
                   return 1;
                 },
                 [](uint8_t*, int c) { rex::cvar::SetFlagByName("fps_limit", std::to_string(kFpsValues[c])); }});
    r.push_back({Screen::kControls, "Mouse Sensitivity",
                 {"0.25", "0.5", "0.75", "1.0", "1.25", "1.5", "2.0", "2.5", "3.0", "4.0"},
                 [] {
                   const int32_t v = REXCVAR_GET(mouse_sensitivity);
                   int best = 3;
                   for (int i = 0; i < 10; ++i)
                     if (std::abs(kSensitivities[i] - v) < std::abs(kSensitivities[best] - v)) best = i;
                   return best;
                 },
                 [](uint8_t*, int c) {
                   rex::cvar::SetFlagByName("mouse_sensitivity", std::to_string(kSensitivities[c]));
                 }});
    r.push_back({Screen::kDisplay, "Aim Assist",
                 {"Off", "On"},
                 [] { return REXCVAR_GET(aim_assist) ? 1 : 0; },
                 [](uint8_t* base, int c) { SetGameAimAssist(base, c == 1); }});
    r.push_back({Screen::kDisplay, "Display Mode",
                 {"Fullscreen", "Windowed"},
                 [] { return FlagOn("fullscreen") ? 0 : 1; },
                 [](uint8_t*, int c) {
                   rex::cvar::SetFlagByName("fullscreen", c == 0 ? "true" : "false");
                   SetWindowFullscreen(c == 0);
                 }});
    r.push_back({Screen::kDisplay, "Resolution (Requires Restart)",
                 {"1280x720 (1x)", "2560x1440 (2x)", "3840x2160 (3x)"},
                 [] {  // resolution_scale (GPU plugin setting)
                   const int scale = std::atoi(rex::cvar::GetFlagByName("resolution_scale").c_str());
                   return scale >= 1 && scale <= 3 ? scale - 1 : 0;
                 },
                 [](uint8_t*, int c) {  // saved now, used at the next start (live switching hung the GPU, R49-R50)
                   rex::cvar::SetFlagByName("resolution_scale", std::to_string(c + 1));
                 }});
    r.push_back({Screen::kDisplay, "V-Sync",
                 {"Off", "On"},
                 [] { return FlagOn("vsync") ? 1 : 0; },
                 [](uint8_t*, int c) { rex::cvar::SetFlagByName("vsync", c == 1 ? "true" : "false"); }});
    r.push_back({Screen::kDisplay, "Aspect Ratio",
                 [] {
                   std::vector<std::string> names;
                   for (int i = 0; i < kAspectChoiceCount; ++i) names.push_back(kAspectChoices[i].name);
                   return names;
                 }(),
                 [] { return AspectChoiceIndex(REXCVAR_GET(aspect_ratio)); },
                 [](uint8_t*, int c) {  // applied live by aspect_ratio.cpp (AspectPerFrame)
                   rex::cvar::SetFlagByName("aspect_ratio", kAspectChoices[c].name);
                 }});
    r.push_back({Screen::kDisplay, "Depth of Field",
                 {"Off", "On"},
                 [] { return REXCVAR_GET(depth_of_field) ? 1 : 0; },
                 [](uint8_t*, int c) { rex::cvar::SetFlagByName("depth_of_field", c == 1 ? "true" : "false"); }});
    r.push_back({Screen::kDisplay, "FPS Counter",
                 {"Off", "On"},
                 [] { return REXCVAR_GET(show_fps) ? 1 : 0; },
                 [](uint8_t*, int c) { rex::cvar::SetFlagByName("show_fps", c == 1 ? "true" : "false"); }});
    return r;
  }();
  return rows;
}

std::vector<Row*> RowsOf(Screen screen) {
  std::vector<Row*> out;
  for (Row& r : Rows())
    if (r.screen == screen) out.push_back(&r);
  return out;
}

std::recursive_mutex g_mutex;
bool g_built = false;

uint32_t PutText(uint8_t* base, uint32_t& at, const std::string& text) {
  const uint32_t start = at;
  for (char c : text) {
    Host(base, at)[0] = 0;
    Host(base, at)[1] = uint8_t(c);
    at += 2;
  }
  Host(base, at)[0] = Host(base, at)[1] = 0;
  at += 2;
  return start;
}

bool EnsureMemory(uint8_t* base) {
  if (g_built) return true;
  auto& rows = Rows();
  const uint32_t block =
      rex::system::kernel_state()->memory()->SystemHeapAlloc(kRowBytes * uint32_t(rows.size()));
  if (!block) return false;
  for (size_t i = 0; i < rows.size(); ++i) {
    Row& row = rows[i];
    row.item = block + uint32_t(i) * kRowBytes;
    std::memset(Host(base, row.item), 0, kRowBytes);
    uint32_t at = row.item + kItemBytes;
    row.label_text = PutText(base, at, row.label);
    for (const auto& c : row.choices) row.choice_text.push_back(PutText(base, at, c));
  }
  g_built = true;
  return true;
}

// Fill a selector the way the game fills Mini Map View.
void BuildItem(uint8_t* base, Row& row) {
  std::memset(Host(base, row.item), 0, kItemBytes);
  REX_STORE_U32(row.item + 0, kSelectorVtable);
  const uint32_t colour = REX_LOAD_U32(kChoiceColour);
  for (uint32_t i = 0; i < 64; ++i) {
    REX_STORE_U32(row.item + 272 + i * 4, 0xFFFFFFFFu);
    REX_STORE_U32(row.item + 528 + i * 4, colour);
  }
  for (uint32_t i = 0; i < row.choice_text.size(); ++i) REX_STORE_U32(row.item + 16 + i * 4, row.choice_text[i]);
  REX_STORE_U32(row.item + 784, uint32_t(row.choice_text.size()));
  int chosen = row.current();
  if (chosen < 0 || chosen >= int(row.choices.size())) chosen = 0;
  REX_STORE_U32(row.item + 788, uint32_t(chosen));
  Host(base, row.item + 792)[0] = 1;
  row.applied = chosen;
  row.shown = true;
}

void SaveSettings() { SaveGameOptions(); }

bool GuestBool(PPCContext& parent, uint8_t* base, void (*fn)(PPCContext&, uint8_t*), uint32_t arg) {
  rex::CallFrame frame(parent);
  frame.ctx.r3.u64 = arg;
  fn(frame.ctx, base);
  return (frame.ctx.r3.u32 & 0xFF) != 0;
}

}  // namespace

// Each frame (frame_rate.cpp): apply rows whose choice changed.
void OptionsMenuPoll(uint8_t* base) {
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  if (!g_built) return;
  bool changed = false;
  for (Row& row : Rows()) {
    // 2026-12-03 bug: entering CONTROLS before DISPLAY "applied" the Display rows' empty memory (choice 0: Shadows
    // Off, 30 fps ...). Rows whose screen hasn't been opened yet are skipped.
    if (!row.shown) continue;
    const int chosen = int(REX_LOAD_U32(row.item + 788));
    if (chosen == row.applied || chosen < 0 || chosen >= int(row.choices.size())) continue;
    row.apply(base, chosen);
    row.applied = chosen;
    changed = true;
    REXLOG_INFO("[saintsrow] options: {} = {}", row.label, row.choices[chosen]);
  }
  if (changed) SaveSettings();
}

REX_EXTERN(__imp__sub_8228BAB0);
void AddRows(PPCContext& ctx, uint8_t* base, Screen screen);

REX_EXTERN(sub_8228BAB0) {  // add a row to the current list menu
  const uint32_t item = ctx.r4.u32;
  {
    // Diagnostic (2026-12-02, moving Mouse Sensitivity to OPTIONS > CONTROLS): log the rows the game adds to any
    // list menu - which function adds them (return address), the row object and its label text.
    static int lines = 0;
    if (lines < 300) {
      const uint32_t label = ctx.r3.u32;
      std::string text;
      if (label >= 0x80000000u && label < 0xA0000000u) {
        for (uint32_t i = 0; i < 48; ++i) {
          const uint8_t hi = Host(base, label + i * 2)[0], lo = Host(base, label + i * 2)[1];
          if (hi == 0 && lo == 0) break;
          text += (hi == 0 && lo >= 32 && lo < 127) ? char(lo) : '?';
        }
      }
      ++lines;
      REXLOG_INFO("[saintsrow] menu row: from {:08X} item {:08X} label {:08X} \"{}\" type {}", uint32_t(ctx.lr), item,
                  label, text, ctx.r5.u32);
    }
  }
  __imp__sub_8228BAB0(ctx, base);
  if (item != kMiniMapItem) return;
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  if (!EnsureMemory(base)) return;
  REX_STORE_U32(kDisplayCursor, 0);  // the screen's cursor isn't reset by the game: start on row 0
  AddRows(ctx, base, Screen::kDisplay);
}

// Add our rows for a screen to the list being built (the row adder, as the game calls it).
void AddRows(PPCContext& ctx, uint8_t* base, Screen screen) {
  for (Row* rp : RowsOf(screen)) {
    Row& row = *rp;
    BuildItem(base, row);
    rex::CallFrame frame(ctx);
    frame.ctx.r3.u64 = row.label_text;
    frame.ctx.r4.u64 = row.item;
    frame.ctx.r5.u64 = 0;
    frame.ctx.r6.u64 = 0xFFFFFFFFFFFFFFFFull;
    frame.ctx.r7.u64 = 1;
    frame.ctx.r8.u64 = 0;
    __imp__sub_8228BAB0(frame.ctx, base);
  }
}

REX_EXTERN(__imp__sub_82288750);
REX_EXTERN(__imp__sub_8216ED48);
REX_EXTERN(__imp__sub_82292CC8);
REX_EXTERN(__imp__sub_82292D68);

REX_EXTERN(__imp__sub_82347BD0);
REX_EXTERN(sub_82347BD0) {  // Display screen input
  if (!g_built) {
    __imp__sub_82347BD0(ctx, base);
    return;
  }
  const auto display = RowsOf(Screen::kDisplay);
  const int restore = 4 + int(display.size());
  const int cur = int(REX_LOAD_U32(kDisplayCursor));
  if (cur >= 4 && cur < restore) {
    Row& row = *display[cur - 4];
    if (GuestBool(ctx, base, __imp__sub_82288750, 0)) {
      const bool left = GuestBool(ctx, base, __imp__sub_8216ED48, kInputLeft);
      const bool right = !left && GuestBool(ctx, base, __imp__sub_8216ED48, kInputRight);
      if (left || right) {
        rex::CallFrame frame(ctx);
        frame.ctx.r3.u64 = row.item;
        frame.ctx.r4.u64 = 1;
        if (left) {
          __imp__sub_82292CC8(frame.ctx, base);
        } else {
          __imp__sub_82292D68(frame.ctx, base);
        }
      }
    }
    // Up / down / back by the game, with a cursor it otherwise ignores: 9 -> 8 = up, 9 -> 0 = down.
    REX_STORE_U32(kDisplayCursor, 9);
    __imp__sub_82347BD0(ctx, base);
    const int n = int(REX_LOAD_U32(kDisplayCursor));
    REX_STORE_U32(kDisplayCursor, uint32_t(n == 8 ? cur - 1 : n == 0 ? cur + 1 : cur));
    return;
  }
  if (cur == restore) {  // Restore to Defaults is the game's row 4
    REX_STORE_U32(kDisplayCursor, 4);
    __imp__sub_82347BD0(ctx, base);
    const int n = int(REX_LOAD_U32(kDisplayCursor));
    REX_STORE_U32(kDisplayCursor, uint32_t(n == 3 ? restore - 1 : n == 4 ? restore : n));
    return;
  }
  __imp__sub_82347BD0(ctx, base);
  const int n = int(REX_LOAD_U32(kDisplayCursor));
  if (cur == 0 && n == 4) REX_STORE_U32(kDisplayCursor, uint32_t(restore));  // up from the top wraps to Restore
}

REX_EXTERN(__imp__sub_82347248);
REX_EXTERN(sub_82347248) {  // help text for the highlighted row
  const uint32_t menu = g_built ? REX_LOAD_U32(kMenuPointer) : 0;
  if (!menu) {
    __imp__sub_82347248(ctx, base);
    return;
  }
  const int restore = 4 + int(RowsOf(Screen::kDisplay).size());
  uint8_t* row = Host(base, menu + 62);
  const uint16_t r = uint16_t(row[0] << 8 | row[1]);
  const uint16_t pretend = r == restore ? 4 : (r >= 4 && r < restore) ? 3 : r;
  row[0] = uint8_t(pretend >> 8);
  row[1] = uint8_t(pretend);
  __imp__sub_82347248(ctx, base);
  row[0] = uint8_t(r >> 8);
  row[1] = uint8_t(r);
}

// OPTIONS > CONTROLS (found 2026-12-03 from the menu-row log; not covered by Saints Reborn): built by sub_82345E38,
// 7 rows (Invert Y ... Crouch Toggle, item 0x8282A84C); input sub_82346B98. Unlike Display it moves up / down with the
// list's own navigation (so extra rows are reached by themselves) and reads the highlighted row (current list
// pointer 0x8370DDC4, u16 +62). Left / right go through a jump table for rows 2-8 - rows 7 and 8 have code there
// that this version never shows. So on our rows (7+) left / right are done here with the selector's own routines,
// and while the original handler runs the game's "input pressed" check answers no for left / right
// (g_hide_left_right), so its row-7 code never sees them.
// 2026-12-03: asking sub_8216ED48 ourselves before the handler never saw a press on this screen. The game's own row-8
// code (jump-table case 6, which would toggle Crouch Toggle's item 0x8282A84C - built for a layout with Crouch at
// row 8) asks left then right at the right moment: while it runs on our row, the real answer is recorded
// (g_seen_left / g_seen_right), the game gets "no", and the press is applied to our row afterwards.
namespace {
thread_local bool g_hide_left_right = false, g_seen_left = false, g_seen_right = false;
}  // namespace

REX_EXTERN(sub_8216ED48) {  // input n pressed?
  if (g_hide_left_right && (ctx.r3.u32 == kInputLeft || ctx.r3.u32 == kInputRight)) {
    ctx.r3.u64 = 0;
    return;
  }
  __imp__sub_8216ED48(ctx, base);
}

REX_EXTERN(__imp__sub_82345E38);
REX_EXTERN(sub_82345E38) {  // OPTIONS > CONTROLS list builder
  __imp__sub_82345E38(ctx, base);
  std::lock_guard<std::recursive_mutex> lock(g_mutex);
  if (!EnsureMemory(base)) return;
  AddRows(ctx, base, Screen::kControls);
}

REX_EXTERN(__imp__sub_82346B98);
REX_EXTERN(sub_82346B98) {  // OPTIONS > CONTROLS input
  const uint32_t list = g_built ? REX_LOAD_U32(kMenuPointer) : 0;
  const auto controls = RowsOf(Screen::kControls);
  const int r = list ? int(uint16_t(Host(base, list + 62)[0] << 8 | Host(base, list + 62)[1])) : -1;
  if (r < kControlsFirstRow || r >= kControlsFirstRow + int(controls.size())) {
    __imp__sub_82346B98(ctx, base);
    return;
  }
  Row& row = *controls[r - kControlsFirstRow];
  // "Input allowed" must be read BEFORE the handler: once it has processed a press it answers no (2026-12-03 - the
  // recorded press was dropped). And sub_8216ED48 uses up a press when it reports it - never ask it twice
  // (a diagnostic that did locked up / down on this row).
  // Row 10+ is past the handler's left / right table (rows 2-8), so the game doesn't ask there: we ask, once each
  // (a reported press is used up), before the handler; the handler still does up / down / back.
  const bool allowed = GuestBool(ctx, base, __imp__sub_82288750, 0);
  g_seen_left = allowed && GuestBool(ctx, base, __imp__sub_8216ED48, kInputLeft);
  g_seen_right = allowed && !g_seen_left && GuestBool(ctx, base, __imp__sub_8216ED48, kInputRight);
  g_hide_left_right = true;  // just in case: the game never sees left / right on our rows
  __imp__sub_82346B98(ctx, base);
  g_hide_left_right = false;
  if (g_seen_left || g_seen_right) {
    rex::CallFrame frame(ctx);
    frame.ctx.r3.u64 = row.item;
    frame.ctx.r4.u64 = 1;
    if (g_seen_left) {
      __imp__sub_82292CC8(frame.ctx, base);
    } else {
      __imp__sub_82292D68(frame.ctx, base);
    }
    REXLOG_INFO("[saintsrow] controls row {}: {} -> chosen {}", r, g_seen_left ? "left" : "right",
                REX_LOAD_U32(row.item + 788));
  }
}
