// saintsrow - ReXGlue Recompiled Project
//
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/platform/env.h>

#include <cctype>
#include <memory>
#include <string>
#include <imgui.h>
#include <rex/rex_app.h>
#include <rex/ui/imgui_dialog.h>

void ApplyStartupGameSettings(uint8_t* base);  // startup_settings.cpp
void LoadGameOptions();                         // startup_settings.cpp: saintsrow_options.txt
float CurrentFps();                             // frame_rate.cpp
void CaptureAspectAtStartup();                  // aspect_ratio.cpp
REXCVAR_DECLARE(bool, show_fps);                // startup_settings.cpp

// FPS counter (OPTIONS > DISPLAY "FPS Counter" / show_fps): a small box in the top-left corner, drawn with the SDK's
// ImGui overlay like its own F3 debug overlay. No input: it never takes the mouse or keyboard.
class FpsCounterDialog : public rex::ui::ImGuiDialog {
 public:
  explicit FpsCounterDialog(rex::ui::ImGuiDrawer* drawer) : rex::ui::ImGuiDialog(drawer) {}

 protected:
  void OnDraw(ImGuiIO& io) override {
    (void)io;
    if (!REXCVAR_GET(show_fps)) return;
    ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.45f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoMove;
    if (ImGui::Begin("##saintsrow_fps", nullptr, flags)) ImGui::Text("%.0f FPS", CurrentFps());
    ImGui::End();
  }
};

bool KbmRebornLayout();  // kbm_layout.cpp
int SrPickHighPerformanceAdapter(std::string* name_out, int* count_out);  // gpu_select_win.cpp
namespace rex::memory { class Memory; }
void NullPageAtStartup();                        // null_page.cpp
void NullPageCommit(rex::memory::Memory* memory);  // null_page.cpp
void KbmAddMouseWheel(int delta);  // kbm_layout.cpp

class SaintsrowApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<SaintsrowApp>(new SaintsrowApp(ctx, "saintsrow",
        PPCImageConfig));
  }

  // Override virtual hooks for customization:
  // void OnPostInitLogging() override {}
  // The stock app only loads a GPU when the gpu_plugin setting names one, and its default is empty - which gave a
  // black window with "no GPU emulation loaded" in the log. Saints Row needs the Xenos GPU (rexgpu-xenos.dll, copied
  // next to the exe by rex_setup.ps1). --gpu_plugin=<name> on the command line still overrides this.
  void OnPreSetup(rex::RuntimeConfig& config) override {
    if (config.gpu_plugin.empty()) config.gpu_plugin = "xenos";
    LoadGameOptions();  // in-game menu choices (after saintsrow.toml, so they win)
    NullPageAtStartup();  // guest 0x00000000-0x0000FFFF reads as zeros (null_page.cpp), before memory is set up
    CaptureAspectAtStartup();  // the picture shape for this session (after the options file)
    SetupKeyboardMouse();
    // Laptops with two graphics chips: use the faster one (gpu_select_win.cpp). A d3d12_adapter the player set wins.
    if (rex::cvar::GetFlagByName("d3d12_adapter") == "-1") {
      std::string name;
      int count = 0;
      const int index = SrPickHighPerformanceAdapter(&name, &count);
      if (index >= 0) {
        rex::cvar::SetFlagByName("d3d12_adapter", std::to_string(index));
        REXLOG_INFO("[saintsrow] graphics: {} Direct3D 12 chips - using the faster one, {} (d3d12_adapter = {})",
                    count, name, index);
      } else if (count > 1) {
        REXLOG_INFO("[saintsrow] graphics: {} Direct3D 12 chips - the first, {}, is already the faster one", count,
                    name);
      }
    }
    // Black squares on character edges. Run R5: the exact (slow) render target path, --render_target_path_d3d12=rov,
    // removes them completely. R6: clamping the 7e3 HDR output on the fast path (rex/sdk-patches/0002, kept - it is
    // correct) did NOT. ROV also forces exact Xbox 360 depth (float24, render_target_cache.cpp: both depth_float24_*
    // flags on). Theory (R7): the game's multi-pass character lighting redraws the skin with depth GEQUAL; with
    // host-precision depth some pixels fail that test and keep the unlit (dark) colour. Same exact depth on the fast
    // path. --depth_float24_convert_in_pixel_shader=false on the command line turns it off again.
    // R7: squares gone, smoother - but no lighting / shadows: that used the cheap TRUNCATING conversion (rounds down).
    // ROV turns on both flags, i.e. ROUNDING to nearest like the Xbox (R8).
    SetGpuDefault("depth_float24_convert_in_pixel_shader", "true");
    SetGpuDefault("depth_float24_round", "true");
    // The game's video mode must stay 1280 x 720: Saints Row hard-codes its frame size, and another mode (the F4
    // overlay's resolution setting writes video_mode_width / _height into saintsrow.toml) gave a black screen
    // (2026-12-02). Sharpness comes from resolution_scale instead; the window size from window_width / _height.
    rex::cvar::SetFlagByName("video_mode_width", "1280");
    rex::cvar::SetFlagByName("video_mode_height", "720");
  }

  // Log the settings actually in effect (after the GPU plugin has loaded and registered its settings), so every test
  // run's log shows what the game really ran with - command line, saintsrow.toml and our defaults combined.
  void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {
    s_app = this;
    fps_counter_ = std::make_unique<FpsCounterDialog>(drawer);
    // No mouse cursor over the game window (the mouse turns the camera). The window's own call, on its thread:
    // mouse_camera.cpp's ShowCursor ran on the game thread, which Windows ignores for this window. SDL hides it only
    // over our window; elsewhere (other screen, after Alt+Tab) it shows as normal.
    app_context().CallInUIThread([this] {
      if (window()) window()->SetCursorVisibility(rex::ui::Window::CursorVisibility::kHidden);
    });
  }

  // Mouse wheel: zooms the pause / taxi / subway map (kbm_layout.cpp). GetAsyncKeyState can't see the wheel.
  void OnMouseWheel(rex::ui::MouseEvent& e) override { KbmAddMouseWheel(e.scroll_y()); }

  // "Display Mode" row: the window may only be switched on its own thread.
  static void SetFullscreen(bool fullscreen) {
    SaintsrowApp* app = s_app;
    if (!app || !app->window()) return;
    app->app_context().CallInUIThread([app, fullscreen] {
      if (app->window()) app->window()->SetFullscreen(fullscreen);
    });
  }

  void OnPreLaunchModule() override {
    NullPageCommit(runtime()->memory());  // 0x00010000-0x00FFFFFF too, before any game code runs
    ApplyStartupGameSettings(runtime()->memory()->virtual_membase());  // startup_settings.cpp
    std::string line = "[saintsrow] settings in effect:";
    for (const char* name : {"render_target_path_d3d12", "depth_float24_convert_in_pixel_shader",
                             "depth_float24_round", "resolution_scale", "draw_resolution_scale_x",
                             "draw_resolution_scale_y", "shadow_map_size", "video_mode_width", "video_mode_height",
                             "fullscreen", "mnk_mode", "mnk_mouse", "single_pass_rendering", "null_textures_white",
                             "rtv_clamp_7e3", "game_tiling_scenario", "shadows", "aspect_ratio", "depth_of_field", "shadow_own_memory", "wait_spin_kick_us", "wait_spin_join_us", "wait_spin_worker_us", "skip_min_load_time", "native_crt", "real_occlusion", "profile_log", "kbm_layout", "present_aspect_x", "present_aspect_y", "fps_unlock", "fps_limit", "havok_step_fix",
                             "shadow_lock_fix", "vsync", "d3d12_adapter", "invalid_call_fatal",
                             "async_shader_compilation", "swap_post_effect", "protect_zero", "null_page_zeros",
                             "wide_frame"}) {
      line += std::string(" ") + name + "=" + rex::cvar::GetFlagByName(name);
    }
    REXLOG_INFO("{}", line);
  }

  // GPU settings live in the GPU plugin DLL, which registers them only when it loads (after OnPreSetup), so a default
  // is passed the way the SDK reads settings at that point: the REX_<NAME> environment variable. The command line
  // still wins.
  static void SetGpuDefault(const char* name, const char* value) {
    std::string env = "REX_";
    for (const char* c = name; *c; ++c) env += char(std::toupper((unsigned char)*c));
    if (!rex::platform::env::get(env)) rex::platform::env::set(env, value);
  }

  // Keyboard & mouse (2026-12-01): the SDK's keyboard/mouse driver turns keys and the mouse into an Xbox controller,
  // but it is off by default. On, with the mouse as the right stick, and a PC-style layout for Saints Row. Each key
  // can still be changed on the command line, e.g. --keybind_y=G (setting names: keybind_a ... keybind_start).
  // A plugged-in controller keeps working alongside.
  static void SetupKeyboardMouse() {
    using rex::cvar::SetFlagByName;
    SetFlagByName("mnk_mode", "true");
    SetFlagByName("mnk_mouse", "false");   // the mouse drives the camera directly (mouse_camera.cpp), not the stick
    if (KbmRebornLayout()) {
      // kbm_layout.cpp merges the keys into the controller state, by context (Saints Reborn's layout); the SDK's
      // fixed bindings would press buttons on top, so they are all cleared.
      for (const char* bind : {"a", "b", "x", "y", "left_trigger", "right_trigger", "left_shoulder", "right_shoulder",
                               "lstick_up", "lstick_down", "lstick_left", "lstick_right", "lstick_press", "rstick_up",
                               "rstick_down", "rstick_left", "rstick_right", "rstick_press", "dpad_up", "dpad_down",
                               "dpad_left", "dpad_right", "back", "start", "guide"}) {
        SetFlagByName(std::string("keybind_") + bind, "");
      }
      return;
    }
    // kbm_layout = classic: the earlier fixed bindings.
    SetFlagByName("keybind_lstick_up", "W");          // move
    SetFlagByName("keybind_lstick_down", "S");
    SetFlagByName("keybind_lstick_left", "A");
    SetFlagByName("keybind_lstick_right", "D");
    SetFlagByName("keybind_right_trigger", "LMB");     // fire
    SetFlagByName("keybind_left_trigger", "RMB");      // lock on / aim
    SetFlagByName("keybind_a", "Space");               // jump / handbrake
    SetFlagByName("keybind_b", "C");                   // B
    SetFlagByName("keybind_x", "R");                   // X (reload / action)
    SetFlagByName("keybind_y", "F,E");                 // Y (get in / out of a car)
    SetFlagByName("keybind_right_shoulder", "Shift");  // RB: sprint ("Press and hold RB to sprint")
    SetFlagByName("keybind_left_shoulder", "Q");       // LB
    SetFlagByName("keybind_lstick_press", "Control");  // left stick click
    SetFlagByName("keybind_rstick_press", "MMB");      // right stick click
    SetFlagByName("keybind_dpad_up", "1");
    SetFlagByName("keybind_dpad_down", "2");
    SetFlagByName("keybind_dpad_left", "3");
    SetFlagByName("keybind_dpad_right", "4");
    SetFlagByName("keybind_back", "Tab,M");            // map
    SetFlagByName("keybind_start", "Escape,Return");   // pause / menus
    SetFlagByName("keybind_rstick_up", "Up");          // arrow keys still steer the camera too
    SetFlagByName("keybind_rstick_down", "Down");
    SetFlagByName("keybind_rstick_left", "Left");
    SetFlagByName("keybind_rstick_right", "Right");
  }
  // void OnLoadXexImage(std::string& xex_image) override {}
  // void OnPostLoadXexImage() override {}
  // void OnPostSetup() override {}
  // void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {}
  // std::unique_ptr<rex::ui::ImGuiDialog> CreateAchievementsOverlay() override;
  // std::unique_ptr<rex::ui::AchievementNotificationDialog>
  // CreateAchievementNotificationDialog() override;
  // void OnShutdown() override {}
  // void OnConfigurePaths(rex::PathConfig& paths) override {}
 private:
  static inline SaintsrowApp* s_app = nullptr;
  std::unique_ptr<FpsCounterDialog> fps_counter_;
};

void SetWindowFullscreen(bool fullscreen) { SaintsrowApp::SetFullscreen(fullscreen); }  // options_menu.cpp

