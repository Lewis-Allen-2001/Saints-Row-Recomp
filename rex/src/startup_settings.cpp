// startup_settings.cpp - game settings written into guest memory before the game starts (2026-12-02).
//
// Found by comparing our start-up with Saints Reborn's (by Whompay, Apache 2.0 - see THIRD_PARTY_NOTICES.md), which
// writes both of these before the game runs, while we only had the render-config rewrite (tiling.cpp):
//  - r_set_tiling_scenario (u32 at 0x827D7834): 0 = "no_aa", 1 = "2x_aa" (the game's default). The game's own
//    single-pass mode; with 2x_aa the game still believes it renders with MSAA in screen strips.
//  - r_shadows (u32 at 0x827D6C90): 0 = off, 1 = stencil shadows only, 2 = shadow maps + stencil shadows (High),
//    3 = shadow maps only.
// Theory being tested (R20): cutscene blur over the whole frame / trees casting no shadow come from one of these
// differing from what the PC-side rendering expects. The log line "[saintsrow] startup game settings" shows the
// game's own values and what was written. -1 = leave the game's value.

#include <rex/cvar.h>
#include <rex/logging.h>

#include <cstdint>
#include <cstring>

REXCVAR_DEFINE_INT32(game_tiling_scenario, 0, "Saints Row",
                     "Game render mode r_set_tiling_scenario: 0 = no_aa (single pass), 1 = 2x_aa (original), -1 = "
                     "leave the game's value")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(shadow_quality, 2, "Saints Row",
                     "Game shadow setting r_shadows: 0 off, 1 stencil only, 2 High (maps + stencil), 3 maps only, "
                     "-1 = leave the game's value")
    .range(-1, 3);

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

}  // namespace

void ApplyStartupGameSettings(uint8_t* base) {
  constexpr uint32_t kTilingScenario = 0x827D7834, kShadows = 0x827D6C90;
  const uint32_t old_tiling = ReadBE32(base, kTilingScenario), old_shadows = ReadBE32(base, kShadows);
  const int32_t tiling = REXCVAR_GET(game_tiling_scenario), shadows = REXCVAR_GET(shadow_quality);
  if (tiling >= 0) WriteBE32(base, kTilingScenario, uint32_t(tiling));
  if (shadows >= 0) WriteBE32(base, kShadows, uint32_t(shadows));
  REXLOG_INFO("[saintsrow] startup game settings: r_set_tiling_scenario {} -> {}, r_shadows {} -> {}", old_tiling,
              ReadBE32(base, kTilingScenario), old_shadows, ReadBE32(base, kShadows));
}
