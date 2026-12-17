# Roadmap

Plan from the bug / graphics review of 2026-12-17 (compared with Saints Reborn by Whompay and its issue list).
Step-by-step notes for each change go in docs/PLAN.md; this file only tracks where each step stands.

Status: **done** = in the repo and confirmed in a test run, **testing** = in the repo, waiting for a test run,
**next** / **later** = not started, **parked** = put aside, with the reason.

## Step 1 - quick fixes on the current SDK (v0.10.0) - done

| Fix | Where | Status |
| --- | --- | --- |
| Hitches while driving: stop waiting for shader compiles at the end of a frame | SDK patch 0009 | done (big hitches ~1/min -> ~0.3/min; the rest aren't compiles - step 4) |
| Timer thread spins (15-37% of a core): sleep instead | SDK patch 0010 | done (under 5% in every profile window) |
| A call to an unknown game function returns 0 instead of stopping the game | SDK patch 0011 | in (none happened in 3 test runs) |
| Play.bat warns when the game copy is a different version from the build's | package.ps1, play.ps1, report.ps1 | in (shows in the next tester package) |
| Laptops with two graphics chips use the faster one | rex/src/gpu_select_win.cpp | in (two-chip PC: correctly kept the RTX 5070) |
| OPTIONS > DISPLAY "Anti-Aliasing" row (Off / FXAA / FXAA Strong), applied at once | options_menu.cpp, SDK patch 0012 | done (reaches the picture within a frame; subtle at 2x resolution) |
| Sharpening row (CAS / FSR) | - | parked: needs the SDK's optional FidelityFX build (experimental, off); see step 4 |

## Step 2 - crash safety and true widescreen - zero page done, widescreen parked

| Fix | Where | Status |
| --- | --- | --- |
| Guest 0x00000000-0x00FFFFFF reads as zeros instead of crashing (as Saints Reborn); near-null writes are logged | rex/src/null_page.cpp | done |
| True widescreen: other shapes draw a real frame of that shape (720 lines, up to 1680 wide = 21:9) instead of stretching 1280 x 720; after a restart | aspect_ratio.cpp, tiling.cpp (wide_frame) | parked: no crash now, but the 3D picture is black - the game sets up the scene copy with a surface width of 0 at 1680 wide; off by default |

- Watch for the other crash / hang causes Saints Reborn hit: audio voices re-created ~200 times running out of memory
  (STATUS_NO_MEMORY), and file / event objects initialised twice freezing a load. Fix only if we see them; the v0.14
  SDK fixes the kernel object part.

## Step 3 - play-test list - testing

Problems Saints Reborn's players reported; checked against our build:

| Problem (Saints Reborn issue) | Our build | Status |
| --- | --- | --- |
| Glasses without lenses (#66) | theory: "constant alpha" blending used the constant's colour; SDK patch 0013 backports ReXGlue v0.14's fix | play-test |
| Texture flicker in the character creator | unknown | play-test |
| Help pop-ups not closing with Start / Esc (#9) | our layout: Esc = Back while a game screen is up; Enter = A, M = Start | play-test |
| Taxi / subway map: W / S drove instead of moving the cursor (#96) | already fixed (kbm_layout.cpp Context::kMap, R59) | play-test |
| NPC voices silent when the camera turns away (#93: 5.1 rear channels dropped) | SDK v0.10 mixes the rear channels into stereo at -3 dB | play-test |
| Taunts getting in the way of consumables with keyboard / mouse (#85) | unknown (issue page not readable here) | play-test |
| Softlock in "Reinforcements" (#74) | unknown (issue page not readable here) | when reached |
| A storefront door (#70) | unknown (issue page not readable here) | when reached |

## Step 4 - SDK v0.14 decision, then frame rate - later

- ReXGlue v0.14.0 is a big rewrite (new settings system, app framework, GPU layout): none of our SDK patches apply
  as they are. If we upgrade, it's done on its own branch. It brings kernel object fixes, faster critical sections,
  GPU blend / constant alpha / stencil back-face fixes, and its own versions of our patches 0007 and 0009.
- Remaining big stutters (0.1-0.35 s, about one every 3 minutes of driving, test 17 Dec): not shader compiles; the
  game waits for the GPU command thread while a new area streams in (theory: texture creation / upload in the
  graphics driver). Look at this with the texture items below.
- Frame rate: the GPU command thread is the bottleneck (86-90% busy). Saints Reborn's answers to try: a replay
  thread, batched uploads, a render-target fast path, a texture lookup cache, skipping uploads whose content didn't
  change, skipping cross transfers.

## Step 5 - features - later

- Sharpening row (CAS / FSR), once the SDK side is available (step 4)
- First-person view (V)
- Hotkeys: F11 fullscreen / window, F10 frame rate cap, F1 frame rate counter
- Quit Game in the pause menu
- Games on Demand copies in Play.bat (no converting first)
- Maybe a build for processors without AVX2
