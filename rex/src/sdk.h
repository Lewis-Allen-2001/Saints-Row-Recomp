// sdk.h - the ReXGlue SDK as the game code in this folder uses it, in one place (SDK v0.15).
//
// Every file here includes this instead of SDK headers. It covers what they need: hooks into the recompiled game
// (REX_HOOK_RAW / REX_EXTERN, from the generated header), our settings, reading and writing any setting by name, the
// log, and calling a game function from a hook. When a new SDK version renames things, this file, saintsrow_app.h and
// kbm_glyphs.cpp are where it shows.
#pragma once

#include "saintsrow_init.h"  // generated from default.xex (out/generated-v15)

#include <rex/logging/log_category.h>
#include <rex/ppc/hook.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace sr {

// ---- our settings: "saintsrow.<name>" in saintsrow.toml ([saintsrow] name = value) and on the command line
// (--saintsrow.<name>=value). The names without "saintsrow." from before SDK v0.15 still work (settings.cpp). ----
rex::SettingOwner& Settings();                                     // settings.cpp
rex::Result<void> RegisterSettings(rex::SettingsRegistry& registry);  // from SaintsrowApp::OnConfigure

// Any setting by name - ours without the scope ("shadows"), the SDK's with it ("gpu.vsync").
void Set(std::string_view name, std::string_view value);      // a choice made in the game: wins over everything
void Default(std::string_view name, std::string_view value);  // our default: saintsrow.toml, command line win
std::string Get(std::string_view name);                       // as text, "" when there is no such setting

// Call a game function from a hook without disturbing the hooked function's registers:
//   { sr::CallFrame call(ctx); call.ctx.r3.u64 = x; __imp__sub_XXXXXXXX(call.ctx, base); y = call.ctx.r3.u32; }
// It works on the thread's own registers (the kernel reads the stack pointer there when it interrupts the call) and
// puts them back at the end, except the floating point mode, which is the thread's. The arguments start as 0.
struct CallFrame {
  PPCContext& ctx;
  explicit CallFrame(PPCContext& registers) : ctx(registers), saved_(registers) {
    for (PPCRegister* r : {&ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10}) r->u64 = 0;
  }
  ~CallFrame() {
    const PPCFPSCRRegister mode = ctx.fpscr;
    ctx = saved_;
    ctx.fpscr = mode;
  }
  CallFrame(const CallFrame&) = delete;
  CallFrame& operator=(const CallFrame&) = delete;

 private:
  const PPCContext saved_;
};

// Guest memory for our own data (menu rows, the shadow map): zeroed, stays until the game closes; 0 = none left.
uint32_t GuestAlloc(uint32_t bytes, uint32_t alignment = 0x20, bool physical = false);  // settings.cpp

// Host pointer of a guest address. Some builds of the SDK keep addresses from 0xE0000000 up 0x1000 further on in host
// memory (v0.10 did on Windows, v0.15 doesn't): always use this or the REX_LOAD / REX_STORE macros, never base + a.
inline uint8_t* Host(uint8_t* base, uint32_t a) { return base + a + REX_PHYS_HOST_OFFSET(a); }

}  // namespace sr

// A setting of ours: SR_SETTING(bool, native_crt, true, "help"[, rex::Range{a, b}, ...]); read with SR_GET(native_crt).
#define SR_SETTING(type, name, value, help, ...) \
  rex::Setting<type> sr_setting_##name(&::sr::Settings(), #name, value, help __VA_OPT__(, ) __VA_ARGS__)
#define SR_SETTING_DECLARE(type, name) extern rex::Setting<type> sr_setting_##name
#define SR_GET(name) (sr_setting_##name.Get())
