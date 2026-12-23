// settings.cpp - our settings on SDK v0.15, and the names from before it.
//
// Each file declares its own settings with SR_SETTING (sdk.h). They all belong to one owner, "saintsrow", which the app
// registers in SaintsrowApp::OnConfigure - before saintsrow.toml, the environment and the command line are read.
// SDK v0.10 had one flat list of names ("shadows", "vsync"); v0.15 groups them ("saintsrow.shadows", "gpu.vsync"). The
// flat names we used keep working in saintsrow.toml and on the command line: the SDK maps some itself, the rest is here.

#include "sdk.h"

#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>

#include <memory>
#include <string>

// Render resolution as one number, as in saintsrow.toml and OPTIONS > DISPLAY: the SDK has one for each direction.
SR_SETTING(int32_t, resolution_scale, 2,
           "Render resolution: 1 = 1280x720 (the game's), 2 = 2560x1440, 3 = 3840x2160. Used from the next start",
           rex::Range{1, 8});

namespace sr {

rex::SettingOwner& Settings() {
  static rex::SettingOwner owner("saintsrow");  // made by the first SR_SETTING, so it outlives all of them
  return owner;
}

namespace {

struct Renamed {
  const char* old_name;
  const char* now;
};
constexpr Renamed kSdkNames[] = {
    {"vsync", "gpu.vsync"},
    {"swap_post_effect", "gpu.xenos.swap_post_effect"},
    {"present_letterbox", "gpu.xenos.present_letterbox"},
    {"async_shader_compilation", "gpu.xenos.async_shader_compilation"},
    {"depth_float24_round", "gpu.xenos.depth_float24_round"},
    {"depth_float24_convert_in_pixel_shader", "gpu.xenos.depth_float24_convert_in_pixel_shader"},
    {"occlusion_query_enable", "gpu.xenos.occlusion_query_enable"},
    {"d3d12_adapter", "gpu.d3d12.adapter"},
    {"render_target_path_d3d12", "gpu.d3d12.render_target_path"},
    {"use_fuzzy_alpha_epsilon", "gpu.d3d12.use_fuzzy_alpha_epsilon"},
    {"null_textures_white", "gpu.d3d12.null_textures_white"},  // sdk-patches/0001
    {"rtv_clamp_7e3", "gpu.d3d12.rtv_clamp_7e3"},              // sdk-patches/0002
};

std::string FullName(std::string_view name) {
  return name.find('.') == std::string_view::npos ? "saintsrow." + std::string(name) : std::string(name);
}

}  // namespace

rex::Result<void> RegisterSettings(rex::SettingsRegistry& registry) {
  if (auto registered = registry.Register(Settings()); !registered) return registered;
  for (const rex::SettingBase* setting : Settings().GetOwnedSettings()) {
    const std::string& name = setting->GetName();
    registry.AddAlias(std::string_view(name).substr(name.rfind('.') + 1), name);
  }
  for (const Renamed& r : kSdkNames) registry.AddAlias(r.old_name, r.now);
  // resolution_scale -> the SDK's pair. The GPU reads it when the game starts; it is called again when
  // saintsrow.toml, saintsrow_options.txt or the command line set it, all before that.
  static rex::ScopeGuard guard = sr_setting_resolution_scale.Bind([](const int32_t& scale) {
    for (const char* name : {"gpu.resolution_scale_x", "gpu.resolution_scale_y"})
      Default(name, std::to_string(scale));
  });
  return {};
}

void Default(std::string_view name, std::string_view value) {
  // Refused when saintsrow.toml, the command line or the F4 overlay already set it - that is the point.
  (void)REX_SETTINGS().SetText(rex::SettingLayer::kTitle, FullName(name), value);
}

void Set(std::string_view name, std::string_view value) {
  if (auto set = REX_SETTINGS().SetText(FullName(name), value); !set)
    REXLOG_WARN("[saintsrow] setting {} = {} not applied: {}", name, value, set.error().GetDescription());
}

std::string Get(std::string_view name) {
  auto setting = REX_SETTINGS().Find(FullName(name));
  return setting ? (*setting)->GetText() : std::string();
}

uint32_t GuestAlloc(uint32_t bytes, uint32_t alignment, bool physical) {
  rex::kernel::TitleRuntime* runtime = REX_RUNTIME();
  if (!runtime) return 0;
  return runtime->GetGuestHeap().SystemHeapAlloc(
      bytes, alignment, physical ? rex::kernel::kSystemHeapPhysical : rex::kernel::kSystemHeapDefault);
}

}  // namespace sr
