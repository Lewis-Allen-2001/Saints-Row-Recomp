# Roadmap

Plan from the bug / graphics review of 2026-12-17 (compared with Saints Reborn by Whompay and its issue list).
Step-by-step notes for each change go in docs/PLAN.md; this file only tracks where each step stands.

Status: **done** = in the repo and confirmed in a test run, **testing** = in the repo, waiting for a test run,
**next** / **later** = not started, **parked** = put aside, with the reason.

## Step 1 - quick fixes on SDK v0.10.0 - done

(SDK patches 0009, 0010 and 0013 below are gone on SDK v0.15: it has its own versions - step 4.)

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
  (STATUS_NO_MEMORY), and file / event objects initialised twice freezing a load. Fix only if we see them; the SDK
  fixes the kernel object part since v0.14.

## Step 3 - play-test list - done (two "when reached" items open)

Problems Saints Reborn's players reported; checked against our build:

| Problem (Saints Reborn issue) | Our build | Status |
| --- | --- | --- |
| Glasses without lenses (#66) | SDK patch 0013 (ReXGlue v0.14 constant-alpha blending) | lenses show; Johnny Gat's flicker in and out during cutscenes - parked |
| Texture flicker in the character creator | - | fine |
| Help pop-ups not closing with Start / Esc (#9) | our layout: Esc = Back while a game screen is up; Enter = A, M = Start | fine |
| Taxi / subway map: W / S drove instead of moving the cursor (#96) | already fixed (kbm_layout.cpp Context::kMap, R59) | fine |
| NPC voices silent when the camera turns away (#93: 5.1 rear channels dropped) | SDK v0.10 mixes the rear channels into stereo at -3 dB | fine |
| Taunts getting in the way of consumables with keyboard / mouse (#85) | - | fine |
| Softlock in "Reinforcements" (#74) | unknown (issue page not readable here) | when reached |
| A storefront door (#70) | unknown (issue page not readable here) | when reached |

## Step 4 - SDK v0.15 (done), then stutters and frame rate - next

ReXGlue v0.15.0 (13 Dec 2026) instead of v0.10.0. The version before it is branch sdk-0.10, with its own folders and
build, so "git switch sdk-0.10" rolls back. How it was done and tested: docs/PLAN.md R72 and R73.

| Item | Status |
| --- | --- |
| Our code, settings, menu rows, keyboard / mouse and scripts moved to v0.15 | in: starts, menus and saved options work on a test machine without a graphics card |
| SDK patches: 13 down to 8: six carried over (v0.15 has the rest, or doesn't need them) and two new | in (0016 and 0017 came later, for the stutters) |
| Freeze on a black screen right after the intro logos, now and then (an SDK bug, v0.10 has it too) | fixed: SDK patch 0014 |
| Direct3D 12 picture, the city, driving, saves | first PC run fine (23 Dec): "way smoother than version 0.10.0" |
| Crash report when closing the game (our button picture thread read memory v0.15 had already freed) | done (closes with code 0) |
| Frame rate and stutters against v0.10 | done: driving 95 fps (v0.10: 85 / 89); short stutters over 20 ms 34 a minute (v0.10: about 20) |
| Short stutters: textures from large memory heaps (SDK patch 0016); with 8 GB of video memory or more a larger texture cache and the console memory in one block | testing (theory: less work in mid-frame when the city streams in) |
| Short stutters: a log line for every slow frame that says what took the time (SDK patch 0017, profiler) | testing |
| Merge into main | done (23 Dec); the version before it is kept as branch sdk-0.10 |

What v0.15 should bring: about ten speed-ups for the GPU command thread (our bottleneck on v0.10, 86-90% busy), sound
decoder and kernel object fixes, constant alpha blending, crash reports in the log, no process-wide guest lock. It needs
Clang 22 or newer (see README.md).

After that, measured first, one at a time:

- Stutters that are left after the test above: fix what the slow-frame log names. One candidate if it is texture
  reloads: `--gpu.xenos.exact_write_invalidation=true` (fewer reloads, but more write faults - docs/PLAN.md R74).
- Frame rate, if the GPU command thread is still the bottleneck. Saints Reborn's answers to try: a replay thread,
  batched uploads, a render-target fast path, a texture lookup cache, skipping uploads whose content didn't change,
  skipping cross transfers.
- Johnny Gat's lenses flickering in cutscenes (step 3): if they still do, try
  `--gpu.d3d12.use_fuzzy_alpha_epsilon=true` (theory: the alpha test flickers on NVIDIA cards).

## Step 5 - features - later

- Sharpening row (CAS / FSR), once the SDK side is available (step 4)
- First-person view (V)
- Hotkeys: F11 fullscreen / window, F10 frame rate cap, F1 frame rate counter
- Quit Game in the pause menu
- Games on Demand copies in Play.bat (no converting first): the v0.15 SDK opens these, and .iso files, directly - so
  Play.bat wouldn't have to copy an .iso out either
- Maybe a build for processors without AVX2
