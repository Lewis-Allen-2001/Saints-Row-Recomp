// startup_settings.cpp - game settings written into guest memory before the game starts (2026-12-02).
//
// Found by comparing our start-up with Saints Reborn's (by Whompay, Apache 2.0 - see THIRD_PARTY_NOTICES.md), which
// writes both of these before the game runs, while we only had the render-config rewrite (tiling.cpp):
//  - r_set_tiling_scenario (u32 at 0x827D7834): 0 = "no_aa", 1 = "2x_aa" (the game's default). The game's own
//    single-pass mode; with 2x_aa the game still believes it renders with MSAA in screen strips.
//  - r_shadows (u32 at 0x827D6C90): 0 = off, 1 = stencil shadows only, 2 = shadow maps + stencil shadows (High),
//    3 = shadow maps only.
// Shadows (2026-12-02, user request: Off / Low / High like Saints Reborn's menu, whose mapping and measurements -
// Low = +7 % fps and less job-thread CPU work, Off = +17 % - this uses): high = 2, low = 3, off = 0, set at start-up
// and live with F7 (the game reads r_shadows every frame).
// Theory being tested (R20): cutscene blur over the whole frame / trees casting no shadow come from one of these
// differing from what the PC-side rendering expects. The log line "[saintsrow] startup game settings" shows the
// game's own values and what was written. -1 = leave the game's value.

#include "sdk.h"

#include <rex/platform/file.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

SR_SETTING(int32_t, game_tiling_scenario, 0,
           "Game render mode r_set_tiling_scenario: 0 = no_aa (single pass), 1 = 2x_aa (original), -1 = "
           "leave the game's value", rex::Range{-1, 1});
SR_SETTING(std::string, shadows, "medium",
           "Shadows: high = shadow maps (1440, sharper) + stencil shadows, medium = the same with the game's "
           "960 map (faster), low = shadow maps only (960), off = none, original = leave the game's value. "
           "F7 in game cycles high / medium / low / off and saves it here; high <-> others needs a restart "
           "for the map size");

SR_SETTING(bool, aim_assist, true,
           "Controller aim assist (the game's slow-down and steer-to-target flags); OPTIONS > DISPLAY");
SR_SETTING(bool, show_fps, false,
           "Small frames-per-second counter in the corner; OPTIONS > DISPLAY");
SR_SETTING(bool, depth_of_field, true,
           "Cutscene depth of field (the game's; works since R48 - its masks shared the shadow map's "
           "missing memory). OPTIONS > DISPLAY");

namespace {

uint32_t ReadBE32(const uint8_t* base, uint32_t addr) {
  uint32_t v;
  std::memcpy(&v, base + addr, 4);
  return __builtin_bswap32(v);
}

void WriteBE32(uint8_t* base, uint32_t addr, uint32_t value) {
  const uint32_t be = __builtin_bswap32(value);
  std::memcpy(base + addr, &be, 4);
}

constexpr uint32_t kTilingScenario = 0x827D7834, kShadows = 0x827D6C90;

// "high" / "medium" / "low" / "off" -> r_shadows value; -1 = leave the game's value. Medium = high's shadows with the
// game's own 960 shadow map (shadow_size.cpp).
int32_t ShadowValue(const std::string& name) {
  if (name == "high" || name == "medium") return 2;
  if (name == "low") return 3;
  if (name == "off") return 0;
  return -1;
}

}  // namespace

void ApplyStartupGameSettings(uint8_t* base) {
  const uint32_t old_tiling = ReadBE32(base, kTilingScenario), old_shadows = ReadBE32(base, kShadows);
  const int32_t tiling = SR_GET(game_tiling_scenario);
  const int32_t shadows = ShadowValue(SR_GET(shadows));
  if (tiling >= 0) WriteBE32(base, kTilingScenario, uint32_t(tiling));
  if (shadows >= 0) WriteBE32(base, kShadows, uint32_t(shadows));
  if (!SR_GET(aim_assist)) {
    base[0x827ACBD5] = 0;
    base[0x827ACBD6] = 0;
  }
  REXLOG_INFO("[saintsrow] startup game settings: r_set_tiling_scenario {} -> {}, r_shadows {} -> {}", old_tiling,
              ReadBE32(base, kTilingScenario), old_shadows, ReadBE32(base, kShadows));
}

// Set the shadow level now ("high" / "low" / "off"): the setting and the game's r_shadows (read every frame).
// Used by F7 and the OPTIONS > DISPLAY row (options_menu.cpp).
void SetGameShadows(uint8_t* base, const std::string& name) {
  sr::Set("shadows", name);
  const int32_t v = ShadowValue(name);
  if (v >= 0) WriteBE32(base, kShadows, uint32_t(v));
}

// In-game choices (OPTIONS > DISPLAY rows, F7) are kept in our own file next to the exe, saintsrow_options.txt
// ("name=value" lines), as Saints Reborn keeps its own files: the SDK's own save rewrites saintsrow.toml without its
// comments. Read in SaintsrowApp::OnConfigure; they win over saintsrow.toml, and the command line wins over them.
namespace {
struct Option {
  const char* name;     // in saintsrow_options.txt
  const char* setting;  // the setting it stands for
};
constexpr Option kOptions[] = {{"shadows", "saintsrow.shadows"},
                               {"fps_limit", "saintsrow.fps_limit"},
                               {"mouse_sensitivity", "saintsrow.mouse_sensitivity"},
                               {"aim_assist", "saintsrow.aim_assist"},
                               {"fullscreen", "ui.fullscreen"},
                               {"vsync", "gpu.vsync"},
                               {"show_fps", "saintsrow.show_fps"},
                               {"aspect_ratio", "saintsrow.aspect_ratio"},
                               {"depth_of_field", "saintsrow.depth_of_field"},
                               {"resolution_scale", "saintsrow.resolution_scale"},
                               {"swap_post_effect", "gpu.xenos.swap_post_effect"}};
constexpr size_t kOptionCount = sizeof(kOptions) / sizeof(kOptions[0]);
std::string g_saved[kOptionCount];  // the values in the file
std::filesystem::path OptionsPath() { return rex::platform::GetExecutableFolder() / "saintsrow_options.txt"; }
}  // namespace

void LoadGameOptions() {
  std::ifstream in(OptionsPath());
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string name = line.substr(0, eq), value = line.substr(eq + 1);
    for (size_t i = 0; i < kOptionCount; ++i) {
      const Option& option = kOptions[i];
      if (name != option.name) continue;
      g_saved[i] = value;
      // The layer between saintsrow.toml and the command line. The graphics settings may not be registered yet; the
      // value then waits for them.
      if (auto set = REX_SETTINGS().SetText(rex::SettingLayer::kEnvironment, option.setting, value); !set)
        REXLOG_WARN("[saintsrow] saintsrow_options.txt: {} = {} ignored: {}", name, value,
                    set.error().GetDescription());
      else
        REXLOG_INFO("[saintsrow] saintsrow_options.txt: {} = {}", name, value);
    }
  }
}

void SaveGameOptions() {
  std::ofstream out(OptionsPath(), std::ios::trunc);
  out << "# Saints Row PC port - choices made in OPTIONS > DISPLAY (and F7). Written by the game.\n";
  for (size_t i = 0; i < kOptionCount; ++i) {
    // A value given on the command line is for that run only: the file keeps its own.
    auto setting = REX_SETTINGS().Find(kOptions[i].setting);
    const bool for_this_run = setting && (*setting)->GetLayer() == rex::SettingLayer::kCommandLine;
    if (!for_this_run) g_saved[i] = sr::Get(kOptions[i].setting);
    if (!g_saved[i].empty()) out << kOptions[i].name << "=" << g_saved[i] << "\n";
  }
}

// F7 (only while the game window is in front): cycle shadows high -> medium -> low -> off, apply, save.
extern "C" {
__declspec(dllimport) short __stdcall GetAsyncKeyState(int);
__declspec(dllimport) void* __stdcall GetForegroundWindow();
__declspec(dllimport) unsigned long __stdcall GetWindowThreadProcessId(void*, unsigned long*);
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
}

void PollShadowHotkey(uint8_t* base) {
  static bool was_down = false;
  const bool down = (GetAsyncKeyState(0x76 /* F7 */) & 0x8000) != 0;
  const bool pressed = down && !was_down;
  was_down = down;
  if (!pressed) return;
  unsigned long pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  if (pid != GetCurrentProcessId()) return;
  const std::string cur = SR_GET(shadows);
  const char* next = cur == "high" ? "medium" : cur == "medium" ? "low" : cur == "low" ? "off" : "high";
  SetGameShadows(base, next);
  SaveGameOptions();
  REXLOG_INFO("[saintsrow] shadows: {} (F7)", next);
}

// Aim assist: two bytes the game reads (0x827ACBD5 slow-down near targets, 0x827ACBD6 steer to target; both 1 by
// default; addresses from Saints Reborn by Whompay, Apache 2.0). Off is re-applied every frame, as the game's own
// toggles can set them again.
void SetGameAimAssist(uint8_t* base, bool on) {
  sr::Set("aim_assist", on ? "true" : "false");
  base[0x827ACBD5] = on ? 1 : 0;
  base[0x827ACBD6] = on ? 1 : 0;
}

void AspectPerFrame(uint8_t* base);  // aspect_ratio.cpp

// Full-screen effects (2026-12-03). The game's debug commands name them (strings at 0x82044A04..): fb_blur toggles
// Fb_params_sim.active_fb_effects[FB_FULLSCREEN_BLUR], fb_dof [FB_DOF_BLUR], fb_dof_depth_* the focal depths. Their
// handler (sub_8217F360 for fb_dof) puts Fb_params_sim at 0x838B4AD8: byte +177 = full-screen blur, +178 = depth of
// field; the floats around +96..+136 hold the focal depths / radii. Cutscenes switch depth of field on; in this port
// it blurs the whole frame (R13 screenshots vs Saints Reborn). With depth_of_field off we hold +178 at 0.
namespace {
constexpr uint32_t kFbParams = 0x838B4AD8;

void FullscreenEffects(uint8_t* base) {
  if (base[kFbParams + 178] && !SR_GET(depth_of_field)) base[kFbParams + 178] = 0;
}
}  // namespace

// R42: the cutscene camera sub_8210AE80 sets the focal depths (+104..+124) and +178 = 1 EVERY frame, before the
// frame is drawn - clearing it at the end of the frame (R41) was too late. Cleared right after it runs instead.
REX_EXTERN(__imp__sub_8210AE80);
REX_HOOK_RAW(sub_8210AE80) {
  __imp__sub_8210AE80(ctx, base);
  if (!SR_GET(depth_of_field)) base[kFbParams + 178] = 0;
}

void EnforceGameSettings(uint8_t* base) {  // every frame (frame_rate.cpp)
  AspectPerFrame(base);
  FullscreenEffects(base);
  if (!SR_GET(aim_assist) && (base[0x827ACBD5] || base[0x827ACBD6])) {
    base[0x827ACBD5] = 0;
    base[0x827ACBD6] = 0;
  }
}
