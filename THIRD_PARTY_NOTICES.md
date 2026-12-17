# Third-party notices

## Saints Reborn by Whompay
https://github.com/whompay/SaintsReborn - Apache License 2.0.
Ideas and game addresses from Saints Reborn are used in this project (see docs/SAINTSREBORN_NOTES.md), currently:
- runtime/tiling.cpp - single-pass rendering (render configs at 0x827D6D38, hook on sub_82183008).
- runtime/occlusion.cpp - occlusion query GetData (sub_825D4748) and its query / report layout.
- rex/saintsrow_manifest.toml - the list of vtable-only function addresses (also found independently by our XenonRecomp run).
- rex/src/tiling.cpp, rex/src/mouse_camera.cpp - render config and camera addresses (our own code).
- rex/src/startup_settings.cpp: the game setting addresses r_set_tiling_scenario (0x827D7834) and r_shadows
  (0x827D6C90), the idea of setting them at start-up, and the Off / Low / High shadow mapping (0 / 3 / 2) with its
  measurements are from Saints Reborn by Whompay (Apache 2.0).
- rex/src/frame_rate.cpp: frame-time pair and limit addresses (0x827AA6D8, sub_82201668 / 0x8208A064,
  sub_82370A68 / 0x8202073C) and the Havok step address 0x8370DC9C from Saints Reborn by Whompay (Apache 2.0), which
  ports the community "Unlock FPS" patch (illusion, Tervel). The Havok step rule (one step per frame up to 60 fps,
  two between 30 and 60) is from the Saints Row 2 Juiced Patch / xenia-canary patch by Clippy95, Tervel and uzis (MIT).
- rex/src/shadow_lock_fix.cpp: the shadow-pool lock bug (sub_822366B8 +268/+264, sub_822335E8 +364/+360, pool
  0x827DD130) from Saints Reborn by Whompay (Apache 2.0).
- rex/src/options_menu.cpp: the OPTIONS > DISPLAY menu mechanics (row adder sub_8228BAB0, Mini Map View selector
  0x8282B16C / vtable 0x82068024 and its layout, Display input sub_82347BD0 with cursor 0x8370EB28, selector routines
  sub_82292CC8 / sub_82292D68, input checks sub_82288750 / sub_8216ED48, help text sub_82347248) are from Saints
  Reborn's options_menu.cpp by Whompay (Apache 2.0); our implementation.
- rex/src/startup_settings.cpp: aim assist flags 0x827ACBD5 / 0x827ACBD6, and the set of OPTIONS > DISPLAY rows
  (mouse sensitivity steps, display mode, V-Sync, FPS counter), follow Saints Reborn by Whompay (Apache 2.0).
- rex/src/aspect_ratio.cpp and SDK patch 0006: the aspect ratio facts (frame struct of sub_8263D8D8, field of view
  sub_8210A860 / camera +188 / byte 0x8370D991 and the game's angle constants, widescreen flag 0x8370D672, the
  choice list), widening the frame and its 1280-wide render configs (including the 1x single-tile ones) and the
  present_aspect_x / _y idea are from Saints Reborn by Whompay (Apache 2.0); our implementation.
- rex_setup.ps1 (Set-PerThreadGuestLocks): per-thread guest interrupt locks instead of one process-wide mutex, with
  the REX_GUEST_GLOBAL_LOCK=1 fallback, follow Saints Reborn's SDK change by Whompay (Apache 2.0); our implementation.
- rex/src/wait_spin.cpp: spin-then-block at the frame kick (0x821894DC), job join (0x82637174) and worker idle
  (0x82636958) waits, and the measured gains behind the defaults, from Saints Reborn by Whompay (Apache 2.0); our
  implementation (in our build the wait wrapper is sub_827174E8).
- rex/src/occlusion.cpp and rex/sdk-patches/0008-async-occlusion-queries.patch: that the game's query GetData
  (sub_825D4748) skips occlusion results in "direct" mode, and the approach of writing query results when the GPU
  has finished (zeroed begin block, no per-query wait), from Saints Reborn by Whompay (Apache 2.0); our implementation.
- rex/src/native_crt.cpp: running the game's memset (sub_82702DD0) and memcpy (sub_82702900) as native host code,
  from Saints Reborn by Whompay (Apache 2.0); our implementation.
- rex/src/kbm_layout.cpp: the context-dependent keyboard / mouse layout (on foot, vehicle, menus, creator,
  cutscenes) and the game-state addresses it reads (player 0x8309ABEC, active screen 0x839E0DF8, pause / creator
  screens, creator flag 0x827B04D4, cutscene flags 0x8370D990 / 991, the vehicle test) from Saints Reborn's kbm.cpp
  by Whompay (Apache 2.0); our implementation.
- tools/kbm_glyphs/kbm_glyphs.cpp and rex/src/kbm_glyphs.cpp: swapping the button prompts for keyboard / mouse
  pictures follows Saints Reborn's design (tools/glyphgen, project/src/glyphs.cpp) by Whompay (Apache 2.0): the file
  formats read (packfile, peg, vf3 fonts, Xenos tiling), which textures and where the controller buttons sit in them,
  the key assignment per context, and finding / patching the textures in guest memory. Our implementation; the
  pictures are drawn by our own code (built-in pixel font), no art is copied. stb_image (public domain / MIT, from the
  SDK's thirdparty folder) decompresses the packfiles.
- rex/sdk-patches/0010-timer-thread-sleeps.patch: letting the SDK's timer thread sleep on a high-resolution waitable
  timer instead of spinning, from Saints Reborn by Whompay (Apache 2.0); our implementation.
- rex/sdk-patches/0011-unknown-calls-return-zero.patch: returning 0 from a call to an unknown guest function instead
  of stopping the game, from Saints Reborn by Whompay (Apache 2.0); our implementation.
- rex/src/null_page.cpp: letting guest addresses 0x00000000-0x00FFFFFF read as zeros instead of crashing, from
  Saints Reborn by Whompay (Apache 2.0); our implementation (through the SDK's heap).
- rex/src/gpu_select_win.cpp: on laptops with two graphics chips, exporting NvOptimusEnablement /
  AmdPowerXpressRequestHighPerformance from the exe and choosing the adapter with the most dedicated video memory,
  from Saints Reborn by Whompay (Apache 2.0); our implementation.
- package.ps1 / package/play.ps1: warning when the game files are a different version from the one the build was
  made for (SHA-1 of default.xex), following Saints Reborn's version check (scripts/setup.ps1) by Whompay
  (Apache 2.0); our implementation.

## ReXGlue SDK
https://github.com/rexglue/rexglue-sdk - BSD 3-Clause License (portions derived from Xenia). The files in
rex/sdk-patches change the SDK's own source and fall under its license.
- rex/sdk-patches/0009-no-wait-for-pipeline-compiles.patch is a backport of the ReXGlue v0.13 change "end a D3D12
  submission without waiting for async pipeline creation" (commit 55b0e8cc), with its thread-safe shader analysis.
- rex/sdk-patches/0013-blend-constant-alpha.patch is a backport of the ReXGlue v0.14 change "blend with the constant
  alpha on D3D12 host render targets" (commit 551f550d, co-authored by Dwreck), the path for hosts without an alpha
  blend factor.
