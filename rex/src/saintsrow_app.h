// saintsrow_app.h - the app around the game, on the SDK's TitleApp (SDK v0.15).
//
// Start-up order: OnConfigure (our settings and defaults, before saintsrow.toml, the environment and the command line
// are read) -> the systems start -> OnInit (every setting has its value, the window is open) -> the game loads ->
// OnTitleLaunch (guest memory is there, no game code has run yet).

#pragma once

#include "sdk.h"

#include <rex/app/title_app.h>
#include <rex/hid/input_system.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/ui/ui_system.h>

#include <imgui.h>

#include <mutex>
#include <string>

void ApplyStartupGameSettings(uint8_t* base);                              // startup_settings.cpp
void LoadGameOptions();                                                    // startup_settings.cpp
float CurrentFps();                                                        // frame_rate.cpp
void CaptureAspectAtStartup();                                             // aspect_ratio.cpp
bool KbmRebornLayout();                                                    // kbm_layout.cpp
int SrPickHighPerformanceAdapter(std::string* name_out, int* count_out, int* memory_mb_out);  // gpu_select_win.cpp
void NullPageAtStartup();                                                  // null_page.cpp
void NullPageCommit(rex::kernel::TitleRuntime& title);                     // null_page.cpp
void KbmGlyphsLeaveMemory();                                               // kbm_glyphs.cpp
void ProfilerStop();                                                       // profiler.cpp
SR_SETTING_DECLARE(bool, show_fps);                                        // startup_settings.cpp

// FPS counter (OPTIONS > DISPLAY "FPS Counter" / show_fps): a small box in the top-left corner, drawn with the SDK's
// ImGui overlay like its own F3 overlay. No input: it never takes the mouse or keyboard. It is only added while the
// setting is on: with any overlay open, every frame waits for the window's thread to draw it.
class FpsCounterDialog final : public rex::ui::DialogBase {
 public:
  bool Draw(ImGuiIO&) override {
    ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.45f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoMove;
    if (ImGui::Begin("##saintsrow_fps", nullptr, flags)) ImGui::Text("%.0f FPS", CurrentFps());
    ImGui::End();
    return true;
  }
  bool NeedsContinuousPaint() const override { return false; }  // drawn with the game's own frames
};

class SaintsrowApp : public rex::app::TitleApp {
 public:
  SaintsrowApp() : TitleApp("saintsrow", GetRecompiledModule()) {}

  // Mouse wheel notches since the last call (kbm_layout.cpp: zooms the pause / taxi / subway map). Any thread.
  static int TakeMouseWheel() { return s_app ? s_app->GetInput().TakeWheel() : 0; }

 protected:
  // Defaults the player can still change (sr::Default), whichever way they set them.
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    if (auto registered = sr::RegisterSettings(settings); !registered) return registered;
    // Saves stay in Documents\saintsrow, where the SDK v0.10 builds keep them (v0.15's own default is a "user" folder
    // next to the exe). The shader cache has a new format, so it gets its own folder and the old one stays usable.
    sr::Default("app.user_root", rex::string::PathToUTF8(rex::platform::GetUserFolder() / "saintsrow"));
    sr::Default("app.cache_root", "{app.user_root}/cache15");
    sr::Default("ui.title", "Saints Row");
    sr::Default("ui.bind.achievements", "F8");  // the SDK's F7 is our shadows key
    // Black squares on character edges (runs R5-R8): the game's multi-pass character lighting redraws the skin with
    // depth GEQUAL, and with the host's more precise depth some pixels fail that test and keep the unlit colour. The
    // Xbox 360's own depth precision (float24, ROUNDED to nearest - truncating lost lighting and shadows) fixes it.
    sr::Default("gpu.xenos.depth_float24_convert_in_pixel_shader", "true");
    sr::Default("gpu.xenos.depth_float24_round", "true");
    // Laptops with two graphics chips: use the faster one (gpu_select_win.cpp).
    std::string name;
    int count = 0, memory_mb = 0;
    const int index = SrPickHighPerformanceAdapter(&name, &count, &memory_mb);
    if (index >= 0) {
      sr::Default("gpu.d3d12.adapter", std::to_string(index));
      REXLOG_INFO("[saintsrow] graphics: {} Direct3D 12 chips - default is the faster one, {} (adapter {})", count,
                  name, index);
    } else if (count > 1) {
      REXLOG_INFO("[saintsrow] graphics: {} Direct3D 12 chips - the first, {}, is already the faster one", count,
                  name);
    }
    // Short stutters (R74): with 8 GB of video memory or more, do less in the middle of a frame when the city streams
    // in. Keep more textures (the SDK: 384 / 768 MB), and set the memory for the console's 512 MB aside at the start
    // instead of piece by piece while playing.
    if (memory_mb >= 7500) {
      sr::Default("gpu.xenos.texture_cache_memory_limit_soft", "1024");
      sr::Default("gpu.xenos.texture_cache_memory_limit_hard", "2048");
      sr::Default("gpu.d3d12.tiled_shared_memory", "false");
      REXLOG_INFO("[saintsrow] graphics: {} MB of video memory - larger texture cache", memory_mb);
    }
    // The game's video mode must stay 1280 x 720: Saints Row hard-codes its frame size, and another mode (the F4
    // overlay's resolution setting) gave a black screen (2026-12-02). Sharpness comes from resolution_scale instead,
    // the window size from ui.window_width / ui.window_height.
    for (auto [setting, value] : {std::pair{"ui.video_mode_width", "1280"}, {"ui.video_mode_height", "720"}})
      if (auto locked = settings.SetText(rex::SettingLayer::kLock, setting, value); !locked)
        REXLOG_WARN("[saintsrow] {} not locked: {}", setting, locked.error().GetDescription());
    LoadGameOptions();  // the choices made in the game's menu: win over saintsrow.toml, not over the command line
    return TitleApp::OnConfigure(settings);
  }

  rex::Result<void> OnInit() override {
    if (auto started = TitleApp::OnInit(); !started) return started;
    s_app = this;
    NullPageAtStartup();       // guest 0x00000000-0x0000FFFF reads as zeros (null_page.cpp), before memory is set up
    CaptureAspectAtStartup();  // the picture shape for this session
    SetupKeyboardMouse();
    // No mouse cursor over the game window (the mouse turns the camera); it shows while an overlay such as F4 is
    // open and outside the window.
    GetInput().SetPointerMode(rex::PointerMode::kHidden);
    fps_setting_ = sr_setting_show_fps.Bind([this](const bool& on) {  // on the game's thread when the menu changes it
      GetUI().PostTask([this, on] {
        if (!on)
          fps_dialog_ = {};
        else if (!fps_shown_)
          fps_dialog_ = GetUI().AddDialog(fps_counter_);
        fps_shown_ = on;
      });
    });
    return {};
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    if (auto launched = TitleApp::OnTitleLaunch(title); !launched) return launched;
    NullPageCommit(title);  // 0x00010000-0x00FFFFFF too, before any game code runs
    ApplyStartupGameSettings(title.GetMembase().GetBase());  // startup_settings.cpp
    // The settings really in effect - command line, options, saintsrow.toml and our defaults combined - so every test
    // log shows what the game ran with.
    std::string line = "[saintsrow] settings in effect:";
    for (const rex::SettingBase* setting : sr::Settings().GetOwnedSettings())
      line += " " + setting->GetName().substr(std::string("saintsrow.").size()) + "=" + setting->GetText();
    for (const char* name :
         {"gpu.driver", "gpu.d3d12.adapter", "gpu.d3d12.render_target_path", "gpu.resolution_scale_x",
          "gpu.resolution_scale_y", "gpu.vsync", "gpu.xenos.swap_post_effect", "gpu.xenos.present_aspect",
          "gpu.xenos.present_letterbox", "gpu.xenos.depth_float24_convert_in_pixel_shader",
          "gpu.xenos.depth_float24_round", "gpu.xenos.async_shader_compilation", "gpu.xenos.occlusion_query_enable",
          "gpu.xenos.exact_write_invalidation", "gpu.d3d12.null_textures_white", "gpu.d3d12.rtv_clamp_7e3",
          "gpu.d3d12.use_fuzzy_alpha_epsilon", "gpu.d3d12.texture_heaps", "gpu.d3d12.tiled_shared_memory",
          "gpu.xenos.texture_cache_memory_limit_soft", "gpu.xenos.texture_cache_memory_limit_hard", "ui.fullscreen",
          "ui.video_mode_width", "ui.video_mode_height", "hid.mnk_mode", "hid.mnk_mouse", "runtime.protect_zero",
          "app.user_root", "app.cache_root"})
      line += std::string(" ") + name + "=" + sr::Get(name);
    REXLOG_INFO("{}", line);
    return {};
  }

  // The game's threads have stopped; its memory is freed right after this. Our own threads have to be out of it.
  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    ProfilerStop();
    KbmGlyphsLeaveMemory();
    TitleApp::OnTitleUnload(title);
  }

  void OnStop() override {
    TitleApp::OnStop();
    fps_setting_ = {};
    fps_dialog_ = {};
    fps_shown_ = false;
    s_app = nullptr;
  }

 private:
  // Keyboard & mouse (2026-12-01): the SDK's keyboard/mouse driver turns keys and the mouse into an Xbox controller,
  // but it is off by default. On, with a PC-style layout for Saints Row. Each key can still be changed, e.g.
  // --keybind_y=G (settings hid.keybind_a ... hid.keybind_start). A plugged-in controller keeps working alongside.
  static void SetupKeyboardMouse() {
    sr::Default("hid.mnk_mode", "true");
    sr::Default("hid.mnk_mouse", "false");  // the mouse drives the camera directly (mouse_camera.cpp), not the stick
    struct Bind {
      const char *button, *classic;
    };
    // kbm_layout = reborn: kbm_layout.cpp merges the keys into the controller state, by context (Saints Reborn's
    // layout); the SDK's fixed bindings would press buttons on top, so they are all cleared.
    // kbm_layout = classic: the earlier fixed bindings, from this table.
    static constexpr Bind kBinds[] = {
        {"lstick_up", "W"},           // move
        {"lstick_down", "S"},         //
        {"lstick_left", "A"},         //
        {"lstick_right", "D"},        //
        {"right_trigger", "LMB"},     // fire
        {"left_trigger", "RMB"},      // lock on / aim
        {"a", "Space"},               // jump / handbrake
        {"b", "C"},                   //
        {"x", "R"},                   // reload / action
        {"y", "F,E"},                 // get in / out of a car
        {"right_shoulder", "Shift"},  // sprint ("Press and hold RB to sprint")
        {"left_shoulder", "Q"},       //
        {"lstick_press", "Control"},  //
        {"rstick_press", "MMB"},      //
        {"dpad_up", "1"},             //
        {"dpad_down", "2"},           //
        {"dpad_left", "3"},           //
        {"dpad_right", "4"},          //
        {"back", "Tab,M"},            // map
        {"start", "Escape,Return"},   // pause / menus
        {"rstick_up", "Up"},          // arrow keys still steer the camera too
        {"rstick_down", "Down"},      //
        {"rstick_left", "Left"},      //
        {"rstick_right", "Right"},    //
        {"guide", ""},
    };
    const bool reborn = KbmRebornLayout();
    for (const Bind& bind : kBinds) sr::Default(std::string("hid.keybind_") + bind.button, reborn ? "" : bind.classic);
  }

  static inline SaintsrowApp* s_app = nullptr;
  FpsCounterDialog fps_counter_;
  rex::ScopeGuard fps_dialog_;   // window thread only
  bool fps_shown_ = false;       // window thread only
  rex::ScopeGuard fps_setting_;
};

int TakeMouseWheel() { return SaintsrowApp::TakeMouseWheel(); }  // kbm_layout.cpp
