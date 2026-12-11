// shadow_size.cpp - bigger shadow map (2026-12-02, user: shadows don't get sharper with resolution_scale).
//
// The game renders the sun shadow into one 960 x 960 D24FS8 depth map, sized by hard-coded 960s at five call sites:
//   0x82186038 sub_825CD1F8(960, 960, D24FS8, ...)       create the EDRAM depth surface   (in sub_82185498)
//   0x821828DC sub_8265A180(960, 960, 1, 1, D24FS8)       create the shadow texture        (in sub_821826B8)
//   0x82182AB0 sub_825D8490(20, &rect {.., .., 960, 960}) resolve depth to the texture     (in sub_82182A30)
//   0x8219DDBC sub_82646808(0, 0, 960, 960, 0)            viewport                         (in sub_8219DCF0)
//   0x8219DDD4 sub_8263E0A8(0, 0, 960, 960, 1)            scissor rectangle                (in sub_8219DCF0)
// No other 960 (integer or float) is involved; the shaders take the size from the texture (getWeights / fetch
// constant), the light projection maps to the whole viewport. Each call is recognised by its return address
// (ctx.lr) and the 960 arguments, and gets shadow_map_size instead.
//
// Memory (R11 black screen): the texture's data is NOT allocated for the texture. sub_821826B8 allocates one buffer
// at startup (0x82182778: sub_826294F0(pool, bytes_per_pixel * max(screen width aligned to 80 * height aligned to
// 32, 921600 = 960 * 960)), stored at +76) that the shadow texture and a screen-sized image share. A bigger map
// overran it (into the frame buffer) -> black screen at 1280 and 1440. That allocation is enlarged to fit too.
//
// Size limit: the map is rendered in the Xbox 360's 10 MB EDRAM (2048 tiles of 80 x 16 samples). 960 x 960 uses
// 720 tiles; 1440 x 1440 uses 1620 - the largest square that fits. Multiples of 80 keep it on whole tiles.
// resolution_scale multiplies this again on the host (1440 at scale 2 = 2880 x 2880).

#include "generated/default/saintsrow_init.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <cstdint>

REXCVAR_DEFINE_INT32(shadow_map_size, 1440, "Saints Row",
                     "Shadow map size in pixels for shadows = high (game default 960; max 1440, multiples of 80)")
    .range(960, 1440);
REXCVAR_DECLARE(std::string, shadows);  // startup_settings.cpp

namespace {

constexpr uint32_t kOriginal = 960;

// R68: the map size follows the shadows quality chosen at start-up - "high" = shadow_map_size (1440), every other
// level = the game's 960 ("medium": the same shadows with the smaller map, ~90 fps where high gave 54-75 downtown).
// Fixed for the session on first use: the texture is made once, and the per-frame viewport / scissor / resolve must
// keep matching it, so a change of quality between high and the others takes effect after a restart.
uint32_t ShadowSize() {
  static const uint32_t size = [] {
    const bool high = REXCVAR_GET(shadows) == "high";
    int32_t s = high ? std::clamp(int32_t(REXCVAR_GET(shadow_map_size)), 960, 1440) : int32_t(kOriginal);
    s -= s % 80;
    REXLOG_INFO("[saintsrow] shadow map size {} x {} (shadows = {})", s, s, REXCVAR_GET(shadows));
    return uint32_t(s);
  }();
  return size;
}

// Two size arguments in registers (rw, rh) - replaced when they are both 960 at the given call site.
inline void Resize(uint64_t lr, uint64_t site, PPCRegister& rw, PPCRegister& rh) {
  if (lr == site && rw.u32 == kOriginal && rh.u32 == kOriginal) {
    const uint32_t s = ShadowSize();
    rw.u64 = s;
    rh.u64 = s;
  }
}

}  // namespace

REX_EXTERN(__imp__sub_826294F0);

// R47 (2026-12-03): the shadow map's memory of its own. sub_821826B8 makes four screen-sized textures (+100 + 52 i,
// memory +64 + 4 i) and then the shadow map texture (+8), whose memory pointer (+4) it copies from screen texture 3's
// (+76): on the Xbox 360 they take turns. In this port, with resolution_scale above 1 OR a shadow map above 960
// (either one alone), cutscene depth of field blurred the whole frame and trees cast no shadow; with both at the
// game's values everything was right (R16, R19, R46 tests; the early build). Theory: the SDK's tracking of resolved
// (scaled) memory goes wrong when the two images share it. The shadow map gets its own block, from the game's own
// allocator... R47 log: the game's pool (0x827DD558) returned 0 for it AND for the enlarged shared request - the
// enlargement below (R11) asked the pool for more than it has, so at 1440 the shadow map had NO memory (address 0).
// R48: the block comes from the SDK's physical system heap instead, and the shared request is no longer enlarged.
REXCVAR_DEFINE_BOOL(shadow_own_memory, true, "Saints Row",
                    "Shadow map in its own memory instead of sharing a screen image's (fixes cutscene blur / tree "
                    "shadows with resolution_scale > 1 or shadow_map_size > 960)");

namespace {
constexpr uint32_t kRenderTextures = 0x829D4EEC;
}  // namespace

void GiveShadowMapOwnMemory(PPCContext& ctx, uint8_t* base) {
  if (!REXCVAR_GET(shadow_own_memory)) return;
  static uint32_t own = 0;
  const uint32_t s = ShadowSize();
  const uint32_t bytes = (4 * s * s + 0xFFF) & ~0xFFFu;  // D24FS8: 4 bytes per pixel
  if (own == 0)  // SDK system memory, physical (textures live in physical memory), 4 KB aligned
    own = rex::system::kernel_state()->memory()->SystemHeapAlloc(bytes, 0x1000,
                                                                  rex::memory::kSystemHeapPhysical);
  const uint32_t shared = REX_LOAD_U32(kRenderTextures + 4);
  if (own != 0) REX_STORE_U32(kRenderTextures + 4, own);
  REXLOG_INFO("[saintsrow] shadow map memory: own block {:08X} ({} bytes) instead of the shared {:08X}", own, bytes,
              shared);
}

REX_EXTERN(sub_826294F0) {  // allocate (pool r3, bytes r4); at this site r11 = bytes per pixel, r10 = pixel count
  if (ctx.lr == 0x82182780 && !REXCVAR_GET(shadow_own_memory)) {
    const uint64_t s = ShadowSize();
    const uint64_t pixels = std::max<uint64_t>(ctx.r10.u32, s * s);
    ctx.r4.u64 = uint64_t(ctx.r11.u32) * pixels;
  }
  __imp__sub_826294F0(ctx, base);
}

REX_EXTERN(__imp__sub_825CD1F8);
REX_EXTERN(sub_825CD1F8) {  // create depth surface (width r3, height r4)
  Resize(ctx.lr, 0x8218603C, ctx.r3, ctx.r4);
  __imp__sub_825CD1F8(ctx, base);
}

REX_EXTERN(__imp__sub_8265A180);
REX_EXTERN(sub_8265A180) {  // create texture (width r3, height r4)
  const bool shadow_texture = ctx.lr == 0x821828E0;  // read before the call (the callee changes lr)
  Resize(ctx.lr, 0x821828E0, ctx.r3, ctx.r4);
  __imp__sub_8265A180(ctx, base);
  if (shadow_texture) GiveShadowMapOwnMemory(ctx, base);
}

REX_EXTERN(__imp__sub_82646808);
REX_EXTERN(sub_82646808) {  // viewport (x r3, y r4, width r5, height r6)
  Resize(ctx.lr, 0x8219DDC0, ctx.r5, ctx.r6);
  __imp__sub_82646808(ctx, base);
}

REX_EXTERN(__imp__sub_8263E0A8);
REX_EXTERN(sub_8263E0A8) {  // scissor rectangle (x r3, y r4, width r5, height r6)
  Resize(ctx.lr, 0x8219DDD8, ctx.r5, ctx.r6);
  __imp__sub_8263E0A8(ctx, base);
}

REX_EXTERN(__imp__sub_825D8490);
REX_EXTERN(sub_825D8490) {  // resolve (flags r4, source rectangle pointer r5: +8 right, +12 bottom)
  if (ctx.lr == 0x82182AB4 && ctx.r5.u32 != 0 && REX_LOAD_U32(ctx.r5.u32 + 8) == kOriginal &&
      REX_LOAD_U32(ctx.r5.u32 + 12) == kOriginal) {
    const uint32_t s = ShadowSize();
    REX_STORE_U32(ctx.r5.u32 + 8, s);
    REX_STORE_U32(ctx.r5.u32 + 12, s);
  }
  __imp__sub_825D8490(ctx, base);
}
