// saintsrow - ReXGlue Recompiled Project
//
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include <rex/cvar.h>
#include <rex/rex_app.h>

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
    SetupKeyboardMouse();
    // Black squares on character edges: fixed in the SDK (rex/sdk-patches/0002-rtv-clamp-7e3.patch) - the fast default
    // render target path now clamps the Xbox 360's 7e3 HDR format like the console. Run R5 proved the cause with the
    // exact (but slow) path: --render_target_path_d3d12=rov.
  }

  // Keyboard & mouse (2026-12-01): the SDK's keyboard/mouse driver turns keys and the mouse into an Xbox controller,
  // but it is off by default. On, with the mouse as the right stick, and a PC-style layout for Saints Row. Each key
  // can still be changed on the command line, e.g. --keybind_y=G (setting names: keybind_a ... keybind_start).
  // A plugged-in controller keeps working alongside.
  static void SetupKeyboardMouse() {
    using rex::cvar::SetFlagByName;
    SetFlagByName("mnk_mode", "true");
    SetFlagByName("mnk_mouse", "false");   // the mouse drives the camera directly (mouse_camera.cpp), not the stick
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
};
