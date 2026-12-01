# Notes from Saints Reborn (whompay/SaintsReborn)

Read on 2026-12-01. Saints Reborn by Whompay, Apache License 2.0
(https://github.com/whompay/SaintsReborn). If we copy any of its code, we keep their
NOTICE and credit "Saints Reborn by Whompay" (Apache 2.0, section 4). The notes below are
our own summary. All addresses are for the same disc version (default.xex) as ours.

## The big difference

They don't use a hand-written renderer. They use the **ReXGlue SDK**, a static recompiler
plus a runtime derived from Xenia: kernel, Xenos GPU on Direct3D 12, XMA audio and input,
with a 72k-line patch of their own on top. Most of our renderer problems (resolves, EDRAM,
tiling, depth, shaders) are things Xenia's GPU code already handles. Strategic option for
later: move our runtime onto the ReXGlue SDK. It's a big change, but it's the path that got
them to "fully playable".

## Things we can take directly (in order of how much they should help us)

1. **Turn off predicated tiling: single-pass rendering.** `render_fixes.cpp` section 1.
   - The game's render configs are 9 entries of 156 bytes at **0x827D6D38**:
     - +0 MSAA (0/1/2)
     - +12 tile count
     - +20..+32 tile rect x1, y1, x2, y2
   - Before the game lays them out (**sub_82183008**), they rewrite every config to no
     MSAA, 1 tile, full screen (copying config 0's rect), then call the original.
   - That's where our 800-wide tiles come from: the frame is split into strips and the
     commands are replayed per strip.
   - They say the replays broke their GPU queue (garbage, damaged textures, freezes).
   - For us this could fix the resolve remapping, the tile seams, the depth-clear
     workaround and maybe the one-frame lighting flicker. **Top candidate.**
2. **Occlusion query results.** In `stubs.cpp`, **sub_825D4748** is IDirect3DQuery::GetData.
   - Lights, lens flares and similar effects are only drawn when their queries report
     visible.
   - With the device's "direct" bit set, the original returns "1 sample" without reading
     results. They replaced it with: sum over tiles of (end - begin) sample counts
     (little-endian at block +16/+20 and +48/+52), "not ready" while the last block still
     holds 0xFFFFFEED.
   - Their SDK also measures queries on the GPU for real.
   - Our EVENT_WRITE_ZPD currently writes fake values. This may matter for the **missing
     fire/explosion effects** and for light visibility.
3. **Unbound textures sample white (1,1,1,1), not black.** This is in their SDK patch,
   applied to all unbound 2D textures. We only tried it for slot 14.
4. **Shadow setting.** Console variable r_shadows (u32) at **0x827D6C90**:
   - 0 = off, 1 = stencil only, 2 = shadow maps + CPU stencil shadows (default),
     3 = maps only.
   - So the character shadows are partly **stencil volumes**, and stencil support matters
     for shadows.
5. **Mouse camera, the right way** (`kbm.cpp`, hook on **sub_8210D518**, the third-person
   camera update; f1 = frame time).
   - Camera state is at 0x827D9778:
     - +320 horizontal turn input, +336 vertical turn input (+324 cleared too)
     - +104..+112 view direction
   - During the call they set the slow-pan multipliers (0x827D9348 H, 0x827D934C V) to 1
     and disable the fast-pan zone (threshold at 0x827D9350), then write
     turn = mouse_pixels × 0.001 × sensitivity / dt. That makes the camera turn exactly
     by the mouse.
   - Inverts are at 0x829B83F2 (bit 0x40 X, 0x20 Y).
   - In vehicles they clear the inputs when the mouse stops, and clamp the turn to
     6 rad/s.
   - This replaces our parked raw-yaw feedback loop, which wobbled.
6. **60 FPS** (`modding/mods/SixtyFPS`).
   - The min/max frame time pair is at 0x827AA6D8 / 0x827AA6DC; the minimum (1/30 s) is
     what caps the game at 30.
   - After **sub_82201668** (per frame; limit read from 0x8208A064) and **sub_82370A68**
     (after loading; limit at 0x8202073C), they write min = 0 and max = the limit.
   - Physics: Havok_step_time float at 0x8370DC9C, set every frame from the real frame
     time (`stubs.cpp`), or cutscene props and doors stutter.
7. **Hang fix: character shadow pool.** Two functions return 0 while still holding a lock,
   which freezes the game once the 2 MB "dupe anim shadows" pool (0x827DD130) runs out:
   - **sub_822366B8**: lock at +268, buffer at +264.
   - **sub_822335E8**: lock at +364, buffer at +360.
   They release the lock in that case.
8. **Stability hooks** (in their manifest):
   - null voice slots in an audio loop (0x821061BC, skip to 0x821061D8)
   - three byte-sized loop bounds clamped to 8 bits (0x8265F50C r10, 0x8265F554 r7,
     0x8265F660 r8)
9. **Performance ideas.**
   - spin-then-block on the render thread's job joins (826370E8 called from 82637174)
   - spin on worker idle waits (82636958) and on the frame kick (821894DC)
   - native memset/memcpy for the guest C library
   - frame cap with a waitable timer
10. **Present / frame flags** (sub_825E54A8, per-frame render entry sub_8262FFE0, main
    loop sub_82185498): device flags they force each frame (dev+19980 = 0, dev+20424 |= 8,
    dev+20080 non-zero, dev+10809 |= 2 "direct").

## Already fine for us

- The 19 vtable-only functions in their manifest are all in our function table.
