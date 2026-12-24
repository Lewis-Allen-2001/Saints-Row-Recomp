# Plan

Last updated 2026-11-30. Detailed history and evidence: FINDINGS.md.

## Where we are

- Boots, menus, Player Creation (both screen halves), intro cutscene, the city: walking, driving, first mission.
- Keyboard and mouse (keybinds.ini). Compiled-shader cache. 
- Sound: music, voices, ambience, car radio (XMA decoded with FFmpeg, played through XAudio2).

## Working rules (v2 - to stop loops)

1. **Read before running.** Reading Xenia, FFmpeg or the game's own recompiled code costs no test runs, so do that
   first. A theory that the reference can settle is never settled with a run.
2. **Every run states its outcome in advance.** Before asking for a run: what each possible result will show and
   what we do next in each case. A run that cannot change the next step is not worth asking for.
3. **Budget per problem: 2 diagnostic runs, then a fix.** If the fix fails, stop and say so; then either go back to
   reading (rule 1) or park the problem with its next step written down. Never a third guess run.
4. **Batch.** One run carries the fix for the current problem and the logging for the next.
5. **Size each problem up front** (number of runs). When the budget runs out, check in with the user before going on.
6. **Mark theories as theories** in FINDINGS.md until a log line confirms them; record what was ruled out.
7. **Build check:** besides compiling each file, check that every function one file calls in another is not hidden
   inside an anonymous namespace (the F9 link error).

## Done: sound (2026-11-30, 3 of 5 budgeted runs)
Menu music, cutscene voices, ambience, car radio. Keys: XMA register writes caught through PPC_MM_STORE_U32 and
handled synchronously; kick masks are byte-reversed (stwbrx); output written in 128-sample subframes; context array
4 MB aligned; FFmpeg XMA2 per 2 KB packet; packet-accurate loops (possible tiny click at loop points).

## Done: hair / eyebrow edges (2026-11-30, 1 of 3 runs) - alpha-to-mask emulated as coverage-fraction blending

## Done: capacity (2026-11-30, 1 of 3 runs) - 3 descriptors per draw + shared texture tables; shared sampler tables
## Done: freezes (2026-11-30, 1 of 2 runs) - background shader compiles, pipeline cache on disk

## Backlog (next)

1. Frame rate: ~29 fps (the console runs at 30). Option: unlock / raise it; find the micro-stutters.
2. ~~Invalid function pointer 0x8241CD70 called from 0x8241C040.~~ Fixed 2026-11-30 (missed switch case; two more found and fixed).
3. Controls: layouts + F1 window done (run 1). Now: automatic on-foot / driving detection (budget 3, F10 memory
   search), then raw mouse camera (estimate 4 runs - check in before starting).
4. Parked: cutscene sleeve flicker (clothing ps 73D0D14B writes black some frames; not a CPU/GPU timing race).
   Next step when resumed: log the textures that shader reads in a good frame vs a bad one.
5. Right-tile depth clear is a workaround: find why the game's own clear draw does not write depth.

## Parked: raw mouse camera (2026-11-30)
- Up/down raw works (0x827D98D8). Left/right: real heading not findable (two searches); feedback loop on the copy
  0x83B92CC8 works only with camera_free.xtbl accel/decel patched, and then wobbles. Off by default
  (RawCameraExperimental). Resume plan in FINDINGS.md.

## Parked: depth-clear workaround (2026-11-30)
- Kept as the permanent fix for the right screen tile (both diagnostics used; pipeline-key and scissor theories ruled
  out). Lead if resumed: mode-5 (depth-only) draws - try no pixel shader for them. Details in FINDINGS.md.

## Parked: lighting / shadow flicker (2026-11-30)
- Whole-scene lighting changes for single frames in cutscenes (sleeves were one case). Ruled out: CPU/GPU timing,
  stale / missing resolved images, missing / skipped draws. Open: per-draw constants or texture contents.
## Next candidates
- ~~Cube / 3D textures~~ Done 2026-11-30 (cube maps; the game uses no 3D textures).
- Explosion / fire effects missing - PARKED 2026-11-30: the effect draws reach the renderer but their vertices land
  off screen (not depth, not culling). Traced (2026-12-01): particle sizes come out 0.3-12 mm from sub_8217D5C8 (envelope * emitter[+68]); emitter
  data / age maths next (FINDINGS).
- Frame rate above 30 / micro-stutters.

## Option 2 shadows - run log (budget 5)
1-2 diagnostics; 3 fix (shadow map no longer overwritten: worked); 4 fix (white stand-in for unset slot-14 light mask).
If run 4 fails: 1 run left - then park and move to option 3 (frame rate, 3 runs).
Run 4 failed (bool130 is 0; reverted). Shadows PARKED after 4 of 5 runs - no third guess. Next: option 3, frame rate (3 runs).

## Option 3 frame rate - run log (budget 3)
Measured: ~30 fps in the city (5700 frames / 192 s).
Code read: VdSwap sleeps to its own 60 Hz slot, on a clock separate from the 60 Hz vblank thread the game waits on.
Theory: double pacing -> the game can miss every other vblank -> 30 fps. Real VdSwap does not sleep.
Run 1 (fix + measurement): F12 toggles the VdSwap sleep; one log line per 5 s with fps, frame-time histogram,
time in the sleep, GPU thread idle %. Expected:
- OFF gives clearly more fps at normal game speed -> run 2 makes OFF the default (fix).
- OFF stays ~30 with 33 ms frames -> the game caps itself at 30 (presentation interval 2) -> 60 needs a game patch (stretch).
- OFF goes too fast / game speeds up -> keep a limiter but tie it to the vblank clock (run 2).
- GPU thread idle near 0% -> our renderer is the bottleneck instead.
Run 1 result: city is a steady 30.0 fps with the sleep ON and OFF (2.00 vblanks per frame) -> the GAME caps itself at
30 (as on the Xbox); menus run at 60. Double-pacing theory disproved (sleep left ON, harmless).
Real finding: in the city the GPU thread is 95-99% busy at 30 fps (idle 1-5%), with dips to 28.6 and 50-180 ms
hitches. So our renderer is at its limit: it causes the dips now, and would block 60 fps later.
Run 2 (diagnostic): ms per frame split into draws / shader+pipeline builds / resolves / swap (GPU wait, Present) /
idle / command parsing. Expected: one bucket dominates -> run 3 fixes that bucket.
Run 2 result (city, ~36 ms frames): draws 13-18 ms, command parsing/other 14-19 ms, resolves 1.8, swap 1.3,
waiting for the graphics card 0.0, shader/pipeline builds ~0. -> Purely CPU cost on our GPU thread, split evenly
between the draw path and the command processor. Graphics card is NOT the limit. Run 3 = fix in those two paths.
Run 3 (FIX, last of budget): code read showed (a) every WAIT_REG_MEM poll and every empty-ring poll used sleep(),
which is >= 1 ms with the 1 ms timer - charged to "other"; (b) 8 KB of vertex+pixel constants written to the
write-combined upload buffer on every draw (~16 MB/frame). Fixes: yield instead of sleep for the first 2 ms of a
wait / 4 ms after the last work; reuse an identical constant block within the frame. Logging now also splits
out WAIT_REG_MEM time and constants+vertex/index copies. Expected: fewer dips below 30, "other" clearly lower.
If not: park frame rate with the new split as the next lead.
Run 3 result: no real change. WAIT_REG_MEM is only 0.2 ms/frame and constants+vertex copies ~1.2 ms, so neither
was the cost. Busy city: draws 16-23 ms (excluding copies ~15-21 ms), "other" 12-18 ms, idle ~1-2%.
Also seen: two hitches with 23 ms and 42 ms of shader/pipeline builds per frame (new shaders compiled mid-game).
FRAME RATE PARKED after 3 of 3 runs. Next leads (in order):
1. Split RendererDraw further (state/PSO lookup, texture lookups + descriptor copies, per-draw diagnostics) and
   split "other" (shader loads/hashing in IM_LOAD, register writes, per-draw maps like g_shaderPairs/CollectTextures).
2. Precompile shaders/pipelines from the saved shader folder at startup - would remove the 100-450 ms hitches.
3. Longer term: move draw translation off the command-processor thread (two threads).
Kept: the yield-not-sleep and constant-reuse changes (harmless, slightly less work).

## New priority (2026-12-01, user): shaders, cube maps, lighting and shadows - fixed and optimised. No fixed run budgets,
## but no loops: every run must either fix something or measure exactly what the next fix needs.
Order: 1 shadows, 2 lighting flicker (likely same bug), 3 cube maps + 3D textures, 4 shader/pipeline stutters.
Shadows run 1 (measure): every pixel shader that samples slot 15 is built with trace hooks; F9 (while playing it now
picks the ground in front of the player, lower middle of the screen) records every instruction result of each such
draw at that pixel -> receiver depth, shadow UV, the fetched texels, the compare and the final light, for the real
ground shader. Batched for item 4: each pipeline build / shader compile over 15 ms is logged (new vs cache, frame).
Shadows run 1 result: no F9 in the log (run ended at 89 s), so no trace. Seen instead: the 40 traced shaders took
3-13 s EACH to compile (the trace hooks make the HLSL huge) -> draws skipped meanwhile -> textures late / see-through.
They're in the shader cache now, so run 1b loads normally. Run 1b: the trace also fires by itself every 450 frames
(frames 1500-6000) on the ground in front of the player - no key press needed.
Note for item 4: normal (untraced) slow builds are pipelines 120-290 ms when built new.
Run 1b result: traces fired (8 of 10) but recorded nothing: (a) the trace used the SCREEN pixel, but scene surfaces
are 800 wide, so the hook waited for pixel (640,612) while the pixel log shows the ground is at surface (400,382);
(b) only the first 64 shadow-shader draws per frame could be traced; (c) the buffer wasn't cleared between traces.
Pixel log did show the final ground draw: ps 87262D797251F454 -> grey 0.173 (that's the shader to read).
Run 1c: pixel mapping as the pixel log, 1024 draws, buffer cleared after each trace, 4 traces (frames 1800-4500).
Run 1c RESULT (trace worked). Ground pixel in front of the player, two frames:
- frame 2701, ps 34AD5E04: shadow coords (0.57, 0.48), receiver depth 0.276, map texels 0.364-0.372 -> d < t -> "in
  shadow"; fade 1 (22 units away) -> sun term x0. Something sits in the map above the ground there (map is ~36 draws:
  characters/props only), or depth conventions differ - open.
- frame 4501, ps F18339A3 (vs A18F7D66): shadow test says LIT (texels 0), but the sun term was already 0 before it:
  N.L = dot(normal-map normal, normalize(light vector interpolant)) = -0.725 -> max(0) = 0. So the ground faces AWAY
  from the sun by our numbers. This is the bigger bug: it removes the sun even with no shadow.
- VS A18F7D66: light vector = tangent-space (c2.xyz - world pos), view vector = (c10 - world pos). Both constants come
  from the game's CPU code each draw. Theory: one of them changes with camera pitch (lit looking down, not ahead).
Run 2 (measure, decisive): log vs c2/c10/c4-7 and ps c5/c40/c254 for the two ground vertex shaders every 30 frames.
Trace hooks switched off again (slow builds).
Run 2 RESULT: the sun/camera constants are steady and sane - c2 (sun, object space) ~(-3000, 3500, 1500), y up,
drifting slowly (time of day); no jump between looking down and ahead. Camera theory DISPROVED.
Re-reading run 1c's trace with this: tangent-space sun vector (L.T, L.B, L.N) = (-0.07, 0.76, -0.64). The sun is
high (L.y ~0.75), so the vector that carries "up" is the BINORMAL, and the fetched vertex NORMAL is horizontal.
All shader maths in between checks out (cross product, dots), so either the vertex data at dword 3 isn't the normal
we think, or our 2_10_10_10 decode is wrong. "Looks lit when looking down" = likely a different ground shader
(distance LOD) that doesn't use these vertex normals.
Run 3 (measure, one shot): raw vertex dwords + our decode of dwords 3/4 for the ground vertex shader A18F7D66.
Run 3 RESULT: our vertex decode is right (props: flat top -> normal (0,1,0), side -> (1,0,0); 2_10_10_10 signed).
Ground mesh normals are tilted ((0.23,0.75,0.62), (0.26,-0.40,0.88)) - looks like z-up object space for terrain.
Run 2's constants fit that: c10 (camera, object space) has z ~ 0.7-1.7 (camera height!) for many draws, while c2
(sun) always has y ~3500 as if every object were y-up, and barely changes between objects.
THEORY: the sun position is not being brought into each object's own space (c10 is, c2 isn't) - so objects whose
space is rotated (terrain) get the sun from the side/below. That is game CPU code (possibly a recompiled vector-
math routine). Run 4 (measure, decisive): every ground draw of 2 whole frames: c2, c10, c4 row, c20 row.
If this doesn't lead to a fix -> park lighting/shadows with notes and move to cube maps.
Run 4 RESULT: theory disproved - c2 (sun) IS converted per object (x/z rotate, y ~3420-3725 = yaw-only objects).
LIGHTING/SHADOWS PARKED (as agreed: no loop). What is known for next time:
- shadow map is correct now (run 3 fix); shadow compare logic works.
- near-ground grey = tangent-space sun vector in the ground pixel shader has the wrong orientation (L.N = -0.64 with
  the sun high). VS maths, vertex decode and constants all check out individually. Next lead: trace the VERTEX
  shader outputs for the ground (no VS trace tool yet), and compare interpolants o3/o5 (both are written from r1 in
  VS A18F7D66 - two different interpolants with the same value is suspicious; check against Xenia's disassembly).
Run 5 = two fixes:
- cube maps stored as 6-face strips (768x128 / 128x768 DXT1) were black: now cut into 6 faces (+X -X +Y -Y +Z -Z).
- shader stutter: pipelines not in the disk cache are built on the background threads; the draw is skipped until
  ready instead of freezing the frame for 120-290 ms.
Diagnostics for lighting removed from the draw path.
Run 5 RESULT: cube-map strips decoded (3 found: 768x128, 128x768, 256x1536). Background pipeline builds: 0 needed
(all came from the disk cache this run, only 4 draws waited) - so it can't have caused anything yet.
NEW: one-frame flicker - a huge blurry tree-foliage shape over the screen for a single frame (video frame at ~166 s,
more around 205 s). Geometry with the wrong vertex transform for one frame = wrong vertex constants. The only change
since the last flicker-free video that touches constants is the per-frame constant-block reuse (frame-rate run 3,
saved ~1 ms). Reverted. Expected: the one-frame foliage flashes are gone.
Run 6 RESULT: flicker NOT caused by the constant reuse (still there after the revert). Car has more shine (cube
strips working). Looking closer at the flicker frames (video 15-16-04 at 125 s and 162.6 s): it is not foliage -
for ONE frame the whole scene is LIT CORRECTLY (sunlit street/buildings, proper shading), then grey again.
So the right lighting data does exist; most frames we read the wrong data. That points to a timing race between
the game's CPU threads writing per-frame data (constants loaded from memory, light/shadow data) and our GPU thread
reading it later. The earlier frame-1-in-N "foliage" frames are the same thing.
Run 7 (no code change): .\test.ps1 -Seconds 300 -Extra "--gpu-sync" (each VdSwap waits for the GPU thread to catch
up). Expected if race: lighting correct most/all frames. If still grey: try --gpu-lag next.
Run 7 RESULT (--gpu-sync): no change - correctly-lit single frames still appear (e.g. video 15-25-01 at 193.4 s,
window frame ~5118). CPU/GPU-thread timing race (that direction) unlikely.
New hypothesis: the grey look is ADDED by a pass (a darkening/fog/shadow pass) and the lit frames are frames where
that pass is skipped or different. Run 8: one log line per frame (drawn / skipped by reason / copies), normal timing,
with a video: match the lit frames (frame number in the window title) to their log lines.

## PAUSED 2026-12-01 15:42 (user: park everything, will say when to continue)
Done today: shadow map no longer overwritten; cube-map strips decoded (car shine); background pipeline builds.
Parked with notes above: lighting/shadows (grey near ground + one-frame correctly-lit flashes = same bug, the
correct data exists; next = capture tool comparing a lit and a grey frame draw-by-draw), frame rate (draw path +
command parsing ~30 ms/frame in busy streets), fire/explosion effects (particle size from emitter data).
Still in the code as diagnostics: per-frame ">> frame N: drawn/skipped/copies" lines (frames 1500-9000), fps/gpu-thread
lines every 5 s, F12 pacing toggle. Remove or keep when resuming.

## RESUMED 2026-12-01 16:00 - Saints Reborn notes (SAINTSREBORN_NOTES.md)
Run T1 (fix): single-pass rendering - all 9 render configs rewritten to 1x / one full-screen tile before
sub_82183008 lays them out (idea from Saints Reborn, credited in THIRD_PARTY_NOTICES.md). --keep-tiling = old.
Expected: no 800-wide strips (log: "single-pass rendering: N render configs changed"), no seam, the scene drawn once
per frame (draw count per frame should roughly halve in the city), maybe steadier lighting. Risk: our renderer has
strip-specific code (resolve remap, depth-clear workaround, pixel-log mapping) that may now misbehave.
Run T1 RESULT: single-pass works (3 configs were 2/4-tile MSAA -> now one 1280x720 tile). User: still flickers, but
the lighting stays on much longer between flickers. Video 16-06-31 ~232 s: lit/grey alternate within a few frames
with IDENTICAL per-frame draw / copy counts -> the difference is a per-frame decision, not missing passes.
THEORY: occlusion queries. Lights only draw while their query reports visible; our GPU thread runs behind the game,
so GetData often finds the result "not ready" -> light hidden -> grey frame; on time -> lit. Single-pass made the
GPU thread faster -> lit more often (fits the user's observation).
Run T2 (fix + check): override GetData (sub_825D4748): not ready -> report visible; ready -> real (end - begin).
Logs finished / not-ready counts every 10 s. --query-original = the game's own. Expected: lighting steady.
Run T2 RESULT: theory half-confirmed - 20-30 % of occlusion queries were NOT ready when the game asked (e.g. 7072
finished / 2931 not ready per 10 s). But answering "not ready" with 1 sample made the city steadily GREY (user: a
step back; video 16-23-10 has fewer flicker jumps but a flat grey look). So the game uses the sample COUNT (likely
visible / expected = how much of a light is seen, scaling its brightness), and our made-up counts are too small.
Run T3 (fix): every occlusion query reports 1280x720 visible samples (fully visible, every frame, consistent).
Expected: lighting steadily LIT. Possible side effect: lights / flares through walls (real GPU queries later).
Run T3 RESULT: user "0 changes" (log_1 236 s run had the override active). Fully-visible answers did not light the
city -> the occlusion-count theory is WRONG for the grey look. T2 / T3 felt worse than T1. Override switched OFF by
default (--query-override turns it on). Lighting parked again; single-pass rendering (T1) kept - it helped.
Next: the ReXGlue trial (Xenia's GPU code handles queries, resolves, EDRAM properly).

## DIRECTION CHANGE 2026-12-01 20:19 - our own port on the ReXGlue SDK
Trial: Saints Reborn (ReXGlue + their fixes) "plays like a finished product" on the user's PC (resolution and fps
options, everything works). User wants this to be THEIR OWN port -> move our project onto the ReXGlue SDK.
Old runtime (runtime\, test.ps1) stays as it is until the new one passes it.
Phases:
1. Stock SDK v0.10.0 (known to build with VS2022 clang on this PC) + a fresh `rexglue init` project in .\rex from
   the user's default.xex. Fix analysis errors in our manifest. Goal: how far does the stock SDK get? (rex_setup.ps1)
2. Boot fixes of our own (sign-in, frame flags for VdSwap, ...) - written by us, using Saints Reborn's notes as a
   map; small pieces reused only with credit (THIRD_PARTY_NOTICES.md).
3. Graphics: the SDK fixes Saints Row needs (nested indirect buffers, waits on memory, unbound textures white,
   occlusion queries) - our own patch to the SDK, kept small.
4. Bring over our game work: single-pass rendering, mouse camera (camera-update hook), input, settings.
5. Features: resolution / fps options, 60 fps (frame-time pair 0x827AA6D8 + Havok step), then upgrade the SDK.
Phase 1 progress: SDK v0.10.0 stock built (VS 2026 clang found), project in rex/, codegen passed after adding 2
functions (+19 vtable-only ones), exe built. First launch: black window, log "no GPU emulation loaded (gpu_plugin
not set)". Fix: our app defaults gpu_plugin to "xenos"; rex_setup copies rexgpu-xenos.dll next to the exe.
Game log: rex\out\build\win-amd64-release\logs\saintsrow_NNN.log.
MILESTONE 2026-12-01 20:46: with the Xenos GPU plugin on, the STOCK SDK + our project is PLAYABLE from the start
(user: "more than what we had in the past week"). Log is clean apart from ~13k "texture fetch constant invalid"
warnings (unset texture slots the game samples - Saints Reborn makes those read as white).
Next: (a) user lists what's wrong vs the Saints Reborn trial; (b) our own fixes in priority order; (c) bring over
single-pass rendering, mouse camera, settings (resolution / fps), 60 fps. Old runtime\ can be retired once rex\
covers everything it did.
Run R1 (first full playthrough on the rex port): looks right (lighting, shadows, fire, cutscenes, HUD). User: black
squares keep popping up on the player / NPCs; no keyboard & mouse yet. Log: only "texture fetch constant has invalid
type" warnings (~14k / 7 min) = the game samples slots it never set; the SDK binds a null view that reads BLACK.
Fix 1 (our first SDK patch, rex\sdk-patches\0001): null texture views read WHITE. Theory: that's the black squares.
Next: keyboard & mouse (SDK has an mnk input driver; camera hook from SAINTSREBORN_NOTES.md item 5).
Run R2: white null textures did NOT remove the black squares (user: still visible in cutscenes) - patch kept (harmless,
matches Saints Reborn); squares need a screenshot / timestamp to find. Keyboard & mouse: SDK v0.10 has an mnk driver
(mnk_mode / mnk_mouse cvars, keybind_* settings, LMB/RMB/MMB key names), off by default -> switched on in our app with
a PC layout (rex/src/saintsrow_app.h). Mouse = right stick for now; the direct camera hook comes next.
Run R3: keys work, the MOUSE doesn't (SDK mnk mouse = right-stick emulation via window capture; didn't move the
camera). Black squares: user screenshots show small dark RECTANGULAR blocks along character silhouettes (head / hat /
shoulder edges) - edge-only, block-shaped -> theory: MSAA edge samples (the game renders 2x/4x MSAA in strips).
Run R4: (1) single-pass rendering ported (rex/src/tiling.cpp: 1x, one tile) - also our planned item; (2) our own mouse
camera (rex/src/mouse_camera.cpp): cursor captured while focused, deltas written as turn input in the camera update
(sub_8210D518) with the game's stick acceleration off during the call; SDK mnk_mouse off (keyboard stays on).
R4 result (2026-12-02, after build fixes: script now loads VS 2022 env explicitly; v0.10 macro names REX_EXTERN /
REX_LOAD_U32): MOUSE CAMERA WORKS ("feels good"). Black squares: still there - more in cutscenes, less in gameplay
-> MSAA strips were not the (whole) cause; single-pass kept.
Run R5 theory: HDR render targets use the Xbox 360 7e3 float format (max 31.875, no NaN / Inf). The SDK's default RTV
path (NVIDIA / AMD) stores them as float16 WITHOUT clamping (dxbc_translator_om.cpp CompletePixelShader_WriteToRTVs
only saturates for gamma); the ROV path packs with PreClampedFloat32To7e3. Too-bright / NaN rim pixels on character
edges -> blur / bloom / DOF (cutscenes) smear them into dark blocks. Test: render_target_path_d3d12=rov (set through
the REX_RENDER_TARGET_PATH_D3D12 environment variable in OnPreSetup - the cvar lives in the GPU plugin DLL, which
registers it later). If the squares go: keep ROV or (faster) an SDK patch clamping 7e3 outputs on the RTV path.
R5 result (2026-12-02): with ROV the black squares are GONE COMPLETELY -> 7e3 theory confirmed. But ROV is much more
stuttery and froze more. Fix: our SDK patch 0002-rtv-clamp-7e3.patch - new system flags kSysFlag_ClampColor0..3To7e3
(set in d3d12 command_processor for 7e3 RTs on the RTV path); the RTV pixel shader epilogue clamps rgb to 0...31.875
(max first, which also drops NaN) and saturates alpha. Default path back to RTV (fast). R6: expect no squares at the
old speed. The SDK rebuilds once (patch stamp changed; only the touched files recompile).
R6 attempt: SDK rebuild (patch 0002) failed - the SDK's build folder was still configured with VS 18's clang (whose C++
headers are gone). rex_setup.ps1: Reset-IfOtherCompiler for the SDK and project build folders (reads the resolved
compiler path from CMakeFiles/*/CMakeCXXCompiler.cmake); SDK build output now saved to rex_sdk_build_log.txt.
R6 result: smooth again, black squares BACK -> the 7e3 output clamp (0002, kept) was not the cause. ROV differs in
more: it also forces exact float24 depth (render_target_cache.cpp: depth_float24_round + _convert_in_pixel_shader).
R7 theory: multi-pass skin lighting (FINDINGS: per-light skin redraws, depth GEQUAL no write, stencil EQUAL) fails the
depth test at some pixels with host depth precision -> unlit dark pixels. Test: depth_float24_convert_in_pixel_shader
on the fast RTV path (set via REX_ env var, SetGpuDefault in saintsrow_app.h). If no: next suspect = EDRAM ownership
transfers (tile-shaped blocks) - needs a closer look before another guess.
R7 result: NO black squares, smoother - but NO lighting / shadows. Exact depth is the squares fix. R7 used
depth_float24_round=false -> kFloat24Truncating (pipeline_cache.cpp: rounds depth DOWN, SV_DepthLessEqual). ROV sets
both flags = rounding to nearest. R8: depth_float24_round=true too (kFloat24Rounding), as ROV.
R8 result: still no lighting / shadows. Game log (saintsrow_010.log vs 008): ~60 "Failed to create graphics pipeline
with VS X" (no PS) - only with depth_float24_convert_in_pixel_shader. Cause: draws WITHOUT a pixel shader (shadow maps,
depth passes) get the prebuilt shaders::float24_round_ps / float24_truncate_ps, whose input signature is the old fixed
layout (TEXCOORD0..16, SV_Position in v17); the vertex shader for a no-PS draw is translated with interpolator mask 0
(SV_Position in o0) -> signatures don't link -> PSO creation fails -> those draws are skipped.
Fix: SDK patch 0003-float24-depth-only-ps.patch - the translator's depth-only pixel shader (no interpolators, matches
the packed VS) now also does the float24 conversion on the host-RT path (CompletePixelShader_DSV_DepthTo24Bit), built
at start-up for rounding and truncating; used instead of the prebuilt bytecode. R9: expect lighting + shadows back,
no squares, fast path.
R9 result (2026-12-02 13:41): BLACK SQUARES FIXED, lighting + shadows back, fast path. A few micro-stutters. Log
(saintsrow_011): 0 pipeline errors; only the known "invalid texture fetch constant" warnings. Stutter theory: first
compile of the new float24 pipeline variants (cached in the shader storage afterwards: 2007 pipelines restored at start).
Done today: build env fixes, mouse camera, single-pass, squares (exact float24 depth + SDK patches 0002/0003).
Next candidates: stutters (re-check on a second run), settings (resolution / fps), 60 fps, retire runtime\.
## Resolution (2026-12-02, user: "let's work on the resolution")
The game hard-codes a 1280x720 frame (Saints Reborn: 82184260 / 8263D8D8). So: (1) render resolution = the SDK's
resolution_scale (draw_resolution_scale_x/y): 2 = 2560x1440, 3 = 3840x2160; (2) screen = fullscreen / window_width /
window_height / monitor / present_letterbox. All via saintsrow.toml next to the exe (the SDK loads it first; GPU-plugin
cvars are held as pending config values until the plugin registers them). rex/saintsrow.default.toml is copied there
by rex_setup.ps1 if missing (never overwritten); F4 = the SDK's settings overlay (saves to the same file).
R10: default resolution_scale = 2. Check sharpness, frame rate, and any new glitches (resolves / UI / shadows).
Later: other aspect ratios (ultrawide / 4:3) = frame size + FOV hooks (Saints Reborn item 9).
R10 result: sharper image at resolution_scale 2; user: shadows don't get sharper. Cause: the game's sun shadow map is
a fixed 960x960 D24FS8 depth map; its PCF softness is per shadow-map texel, so screen resolution doesn't change it.
R11: rex/src/shadow_size.cpp - own cvar shadow_map_size (default 1440, 960..1440, multiples of 80; in saintsrow.toml).
The 960s at five call sites (found in the generated code): create depth surface sub_825CD1F8 (ret 0x8218603C), create
texture sub_8265A180 (0x821828E0), resolve sub_825D8490 rect +8/+12 (0x82182AB4), viewport sub_82646808 (0x8219DDC0),
scissor sub_8263E0A8 (0x8219DDD8); overridden by return address + 960 arguments. No float 960 / 1/960 in the code.
EDRAM: 1440^2 depth = 1620 of 2048 tiles (960 = 720). Risk: if something else lives in EDRAM after tile 720 during
the shadow pass -> corruption; then try 1280.
R11 result: BLACK SCREEN (also with shadow_map_size 1280). Cause found: the shadow texture's data lives in a buffer
sub_821826B8 allocates at start-up (sub_826294F0 at return 0x82182780: bpp * max(screen 80x32-aligned area,
921600 = 960^2), stored at +76, shared with a screen-size image) - a bigger map overran it. Fix: that allocation is
enlarged to bpp * max(area, size^2). Also: the F4 overlay had saved video_mode_width/height = 2560x1440 to
saintsrow.toml (another black-screen cause: the game hard-codes 1280x720) - now pinned to 1280x720 in OnPreSetup.
User to delete saintsrow.toml so it is recreated from the defaults (resolution_scale had dropped out of it).
R12 (2026-12-02 14:54): picture back with shadow_map_size 1440 (buffer fix works). User: blur across the screen in
parts of the first cutscene; trees don't cast shadows in the city. R13 A/B with shadow_map_size = 960: same ->
NOT caused by the shadow change (pre-existing). Open: is either one the original game's behaviour (cutscene depth of
field; tree shadows) - compare with the Saints Reborn trial build / screenshots before changing anything.
R13 screenshots (ours vs Saints Reborn, same spots): (1) cutscene: ours blurs the WHOLE frame (depth of field treats
everything as out of focus), SR sharp; (2) city tree: SR casts a big leaf shadow on wall / pavement / car, ours none.
Both read depth copies (DOF: scene depth; shadows: the shadow map). Saints Reborn does NOT use
depth_float24_convert_in_pixel_shader (they fix the squares some other way). R14 A/B (no rebuild needed beyond the
script): rex_test.ps1 -GameArgs '--depth_float24_convert_in_pixel_shader=false' (command line beats our REX_ env
default). Expect: squares back; if blur + tree shadows are fixed -> the float24 path breaks the depth copies.
R14/R15: user saw no change with -GameArgs depth_float24 off, then resolution_scale=1 - BUT the black squares did not
come back with exact depth "off", so the options may never have reached the game (unverifiable: the log doesn't record
settings). Added: OnPreLaunchModule logs "[saintsrow] settings in effect: ..." (after the GPU plugin registered its
settings). R16: repeat resolution_scale=1 and read that line.
R16: settings line confirms -GameArgs works (resolution_scale=1 applied) - blur + tree shadows unchanged, so NOT
resolution, shadow size or exact depth. Found: our tiling.cpp overwrote ALL 9 render configs with config 0's
1280x720 rect; Saints Reborn skips configs already at MSAA 0 + 1 tile (they keep their own rect - likely the shadow /
depth-of-field configs). R17: same skip in ours. Expect: sharp cutscenes, tree shadows.
R17/R18: tiling skip fix and gpu_allow_invalid_fetch_constants=true: no change to the blur / tree shadows. Stop
guessing: every one of our rendering changes now has a switch (default on): single_pass_rendering (exe),
null_textures_white (SDK patch 0001, init), rtv_clamp_7e3 (patch 0002), plus the existing depth_float24_* and
shadow_map_size. rex_test.ps1 -Stock turns them all off; the settings line logs all of them.
R19: -Stock. Same blur / no tree shadows -> SDK GPU bug (not ours); fixed -> halve the list.
R19 (-Stock, all our rendering changes off): blur + missing tree shadows UNCHANGED -> bug is in the stock SDK GPU path,
not ours. Saints Reborn (no blur, tree shadows) replaces big parts of the rendering with native code (native_*.inc,
direct depth resolve, own post effects) - no single targeted fix found in their patch for this. User (16:02): stop
looping, weekly usage is limited. PARKED with notes: next step, if resumed, is evidence not guesses - one GPU frame
capture (RenderDoc / PIX) of the blurred cutscene frame and of the tree spot, to see which input (scene depth copy for
the depth of field; shadow map / tree draws in the shadow pass) is wrong. Don't repeat R12-R19.
## R20 (2026-12-02): compared notes with Saints Reborn (user request)
Their history (82 commits) and docs never mention cutscene blur or tree shadows; their render_fixes sections are
mostly air-view / performance; native city shader is OFF by default. Concrete start-up differences found in their
main.cpp / options_menu.cpp: (1) r_set_tiling_scenario 0x827D7834 = 0 ("no_aa"; game default 1 = 2x_aa) - the game's
own single-pass mode, on top of the render-config rewrite; (2) r_shadows 0x827D6C90 = 2 (High). Ours did neither.
rex/src/startup_settings.cpp now writes both in OnPreLaunchModule (cvars game_tiling_scenario / shadow_quality, -1 =
leave) and logs the game's own values ("startup game settings" line).
R20 result: no change. Log: r_set_tiling_scenario 1 -> 0, r_shadows 2 -> 2 (game default already High). Ruled out.
Kept (matches Saints Reborn, harmless). Ruled out so far for blur / tree shadows: exact depth, resolution scale,
shadow map size, tiling configs, invalid fetch constants, all our patches (-Stock), start-up settings. PARKED -
only evidence-based next step left: GPU frame capture (RenderDoc) of a blurred cutscene frame + the tree spot.
## 60 fps + freeze fix (2026-12-02, user: park blur / tree shadows, do these)
rex/src/frame_rate.cpp: after sub_82201668 (per frame, limit 0x8208A064) and sub_82370A68 (after loading, limit
0x8202073C) the frame-time pair 0x827AA6D8/DC = (0, limit); Havok_step_time 0x8370DC9C follows the real frame time after
sub_8262FFE0 (dt <= 1/60: dt; 1/60..1/30: dt/2; else the game's value). Settings fps_unlock, havok_step_fix.
rex/src/shadow_lock_fix.cpp: sub_822366B8 (+268 lock, +264 buffer) / sub_822335E8 (+364, +360) - if they return 0
with no buffer and this thread one level deeper in the lock, leave it (log "shadow buffer full"). Setting
shadow_lock_fix. R21: expect ~60 fps (vsync), smooth doors / cutscene props, no freeze in long fights.
R21 result (16:25): 60 fps feels right, no freezes, "felt great"; small fps dips in crowded areas. Log: Havok step
game value 0.01667 s, fix on; no "shadow buffer full" events this session (guard not needed yet). Note: the run's
log is ~27 MB (5 rotations), almost all the repeated "Texture fetch constant ... invalid type" GPU warning - logging
that many lines costs CPU; candidate first step for the crowded-area dips (plus Saints Reborn perf item 9).
## Crowded-area dips (2026-12-02, R22)
Step 1: SDK patch 0004-quiet-invalid-fetch-warning.patch - the "invalid type" texture fetch warning (tens of
thousands per session, ~27 MB of log at 60 fps) logs the first 20 in full, then one count per minute. Step 2:
measurement - frame_rate.cpp logs "[saintsrow] fps: average, slowest frame, frames over 20 ms" every 10 s. If dips
remain, next: Saints Reborn perf item 9 (job-join spin, worker idle spin, frame kick) guided by these numbers.
R22 result + numbers (saintsrow_030): warning flood fixed (33,760 -> 3 summary lines). fps log: calm areas 120-130 fps
(uncapped - vsync doesn't cap: SDK allows tearing/VRR), crowds 51-58 fps with up to 221/510 frames > 20 ms and 25-100
ms spikes; occasional ~2 s frames (likely streaming / loading). Two problems: (1) uncapped swing 130 <-> 55 feels like
stutter; (2) real CPU-bound slow frames in crowds. R23: fps_limit (default 60) - frame pacing on a 1/60 grid after
sub_8262FFE0 (high-resolution waitable timer to ~1 ms before the deadline, then spin; late frame resets the grid).
Next if crowds still dip: Saints Reborn perf item 9 (render-thread job-join spin 826370E8 from 82637174, worker idle
spin 82636958, frame kick 821894DC).
R23 result (18:33): fps cap works (user also tried 180). Dips remain in crowds and when driving fast. Log: at cap 60
mostly exactly 16.7 ms; crowds/driving 120-190 of ~600 frames > 20 ms, 30-110 ms spikes; recurring ~2005 ms frames
about once a minute in both sessions (a 2 s timeout signature). Checked and ruled out: guest calls with 2000 are a
random-range helper (sub_826299C8) and other leaf helpers, not waits; the SDK's only 2 s timeout is the XMA decoder
shutdown. Saints Reborn's job-wait spins are sub-ms latency savings, not this.
R24: evidence run - --perf_log_csv=..\rex_perf.csv (SDK per-frame counters: frame time, draw calls, command buffer
stalls, XMA, texture / pipeline cache misses, critical-region contentions). Correlate slow and 2 s frames with them.
R24 (perf CSV): no file - the SDK's perf_log_csv is never wired up in v0.10 (SetCsvLogPath / WriteCsvFrame never
called, counters never incremented). Logs still showed: pipeline storage 2331 -> 2331 -> 2333 -> 2338 across runs
(pipeline compiles are NOT the driving stutter); the ~2 s frames are exactly 3 per session regardless of length
(fixed moments - likely the game's own loading points, not gameplay). Remaining dips = CPU load (crowds, streaming).
R25: our rex/CMakePresets.json had no -march -> recompiled game code built for baseline x86-64 (SSE2). Now
-march=x86-64-v3 (AVX2 / FMA / BMI, CPUs from ~2013; same level as Saints Reborn's base preset) with
-ffp-contract=off (no FMA contraction of separate PPC mul + add - keeps Xbox 360 float results). Full rebuild.
R25 result (18:53): user: "a lot smoother, fewer dips"; biggest dip driving towards Freckle Bitch's looking at
downtown Stilwater. Numbers (fps_limit 180, frames > 20 ms, excluding the 2 s loading frames): R23 3.4%, R24 3.3%,
R25 3.8% - not measurably different (routes differ; uncapped 180 swings). Keep x86-64-v3 (no harm, matches Saints
Reborn) but don't claim a proven gain. Next: the downtown-view dip - GPU or CPU? Same spot with resolution_scale=1
(4x fewer pixels): dip gone -> GPU-bound (resolution / shadow size cost); unchanged -> CPU (draw-call count / render
list; Saints Reborn sections 16/18, occlusion fix #2).
R26 (18:59): resolution_scale=1 - the downtown / busy-area dips remain -> CPU-bound, not GPU. Saints Reborn's occlusion
GetData fix (sub_825D4748) does NOT apply: the bug only exists because they force the device "direct" bit every frame
(their item 10), and it affects lights / flares, not buildings (buildings: PVS). Next = profile, not guess: the SDK is
built with Tracy (REXGLUE_ENABLE_TRACY ON, TracyClient.dll; Tracy 0.13.1 per rex-sdk/thirdparty/tracy). Capture with
tracy-capture.exe 0.13.1 at the downtown spot, export with tracy-csvexport.exe, analyse per-thread zone times
(game threads vs the GPU command processor turning draws into D3D12).
## Shadows Off / Low / High (2026-12-02 19:09, user request; Tracy capture scrapped)
Saints Reborn's menu maps onto r_shadows (0x827D6C90): High = 2 (maps + CPU stencil shadows, game default), Low = 3
(maps only: +7 % fps, -0.7 CPU cores of job-thread work in their measurement), Off = 0 (+17 %). Ours: string setting
shadows = "high" / "low" / "off" ("original" = leave) in saintsrow.toml (replaces the numeric shadow_quality), applied
at start-up; F7 in game (window in front only) cycles high -> low -> off, writes r_shadows live, saves saintsrow.toml
(rex::cvar::SaveConfig - note: like F4, this also saves any command-line test options of that run). R27: check each
level looks right and whether Low helps the crowd / downtown dips.
## In-game options rows (2026-12-02 19:12, user: "implement it into the game settings, the same as theirs")
rex/src/options_menu.cpp: our rows in the game's OPTIONS > DISPLAY list after Mini Map View (Saints Reborn's
mechanism): "Shadows" Off / Low / High and "Frame Rate Limit" 30 / 60 / 90 / 120 / 144 / Unlimited. Applied live
(OptionsMenuPoll each frame from frame_rate.cpp) and saved to saintsrow.toml. F7 kept. More rows (resolution scale,
mouse sensitivity, ...) can be added to Rows() later. R28: check the rows appear (front-end and pause menu Display),
left / right change them, up / down / Restore to Defaults still work, choices survive a restart.
R28 result (19:32): menu rows work (left / right, live). NOT kept after restart. Cause: rex::cvar::SaveConfig rewrites
the whole saintsrow.toml with only the non-default values it knows: resolution_scale (and all comments) were dropped
(next run started at 1x) and fps_limit didn't come back. Fix: in-game choices (menu rows, F7) now go to our own
saintsrow_options.txt next to the exe ("name=value": shadows, fps_limit), read in OnPreSetup (after the SDK's
LoadConfig) and applied as runtime values; SaveConfig no longer used. User to restore resolution_scale = 2 in
saintsrow.toml (or delete it so the defaults come back).
R29 result (19:45): menu choices persist across restarts (saintsrow_options.txt). Options rows DONE.
Possible next rows (Saints Reborn has them): resolution scale (needs a live rebuild of the GPU context), mouse
sensitivity, aim assist, windowed, vsync, show fps, aspect ratio.
## More options rows + sprint (2026-12-02 19:47)
Sprint (Left Shift -> RB) never worked: the SDK's keyboard driver matches modifiers EXACTLY, so a bare "Shift" or
"Control" bind can never fire (its own comment says so), and W/A/S/D went silent while Shift was held. SDK patch
0005-mnk-bare-modifier-binds.patch: binds without a modifier prefix fire whatever modifiers are held (prefixed binds
like "Shift+Up" stay exact). Also fixes crouch (Control).
New OPTIONS > DISPLAY rows: Mouse Sensitivity (0.25-4.0 -> mouse_sensitivity %, mouse_camera.cpp), Aim Assist (game
flags 0x827ACBD5/D6, off re-applied every frame), Display Mode (fullscreen cvar + Window::SetFullscreen on the UI
thread), V-Sync (SDK vsync), FPS Counter (show_fps: our own ImGuiDialog, top-left, no input; CurrentFps smoothed in
frame_rate.cpp). All saved in saintsrow_options.txt (GPU settings not yet registered at load -> REX_<NAME> env var).
Aspect ratio NOT done yet: needs game hooks (frame size sub_8263D8D8 / sub_82184260, FOV sub_8210A860, widescreen
flag 0x8370D672, presenter aspect) + restart - next step after these are tested.
R30 (20:04): all new rows work. User: move Mouse Sensitivity to OPTIONS > CONTROLS; hide the cursor in game.
Cursor: mouse_camera's ShowCursor ran on the game thread (Windows ignores it for a window owned by another thread)
-> OnCreateDialogs: window()->SetCursorVisibility(kHidden) on the UI thread (SDL: hidden only over our window).
Controls row: Saints Reborn never touched that screen. List builders near the Display one (sub_82347478, 4 rows):
sub_82344AC0 (5 rows), sub_82345E38 (7 rows) - items are passed in registers. Diagnostic run: the row-adder hook logs
every menu row ("[saintsrow] menu row: from <ret> item <obj> label <text>"); user opens OPTIONS > CONTROLS once.
Then: find that screen's input handler / cursor / help text like sub_82347BD0 / 0x8370EB28 / sub_82347248.
R31 (2026-12-03): cursor hidden - confirmed. Menu-row log: OPTIONS > CONTROLS = builder sub_82345E38, 7 rows (Invert Y,
Invert Rotation, Left Stick Accel/Brake, Vertical / Horizontal Sensitivity, Vibration, Crouch Toggle = item
0x8282A84C); AUDIO = sub_82344AC0, 5 rows. Controls input sub_82346B98: list navigation for up / down, highlighted row
from list (0x8370DDC4)+62, left / right via a jump table for rows 2-8 (rows 7-8 have code this version never shows).
Mouse Sensitivity moved there as row 7: added after Crouch Toggle; on our rows left / right done by us
(sub_82292CC8 / D68), and while the original handler runs sub_8216ED48 answers "no" for inputs 39 / 40 so its row-7
code can't act. R32: check the row appears last in Controls, changes the mouse speed, up / down / back still work,
other Controls rows unaffected, nothing odd in the help text.
R32 result: row shows in Controls, but the game treats it as Restore to Defaults (help text) and left / right do
nothing. Cause (theory): Controls has its own Restore to Defaults row 7 (not added through sub_8228BAB0); adding ours
after Crouch Toggle made ours row 7 and pushed Restore to 8. Fix: Controls rows now added after the whole builder
sub_82345E38 returns (ours from row 8, Restore stays 7). Left / right: unproven - diagnostic lines "[saintsrow] controls
row N (...): input allowed X, chosen Y" and "... left/right -> chosen" show what our handler sees.
R33 result: row sits under Restore (row 8) - fixed. Left / right still nothing. Log: our handler on row 8, input
allowed, but our own sub_8216ED48(39/40) never true. The game's row-8 code (case 6 at 0x8234713C) asks 39 then 40
itself (and would toggle Crouch Toggle's item 0x8282A84C - layout with Crouch at row 8). Fix: while the original
handler runs on our row, sub_8216ED48 records the real 39 / 40 answer, returns no, and we apply it to our selector
after. Log "[saintsrow] controls row 8: left/right -> chosen N".
R34 result: left / right still nothing; NEW BUG: entering CONTROLS reset the Display rows. Log 17:36:15: right after the
Controls builder, OptionsMenuPoll "applied" all 6 Display rows at choice 0 (Shadows Off, 30 fps, ...) - their items had
never been filled (Display not opened yet), memory 0 -> read as a choice. Fix: Row::shown, set by BuildItem; unshown
rows skipped. (Happened only now because Display used to be opened first.) User's saintsrow_options.txt was saved
with those defaults - they re-set Display once.
Left / right: no snoop line at all -> the game's row-8 code didn't ask 39 / 40. Diagnostic: every sub_8216ED48 query
made while the original Controls handler runs on our row ("controls handler asks input N from <ret>: pressed") and
handler calls ("controls handler on row N (call K)").
R35 result: reset fixed; NEW: locked on the row (no up / down). Log: the Controls handler asks input 37 (up) from
82346BE0, 38 (down) from 82346C2C, and on our row 39 (left) from 82347144 / 40 (right) from 823471A4 (case 6) - and
they ARE true when pressed. The lock was the diagnostic: sub_8216ED48 uses up a press when it reports it, and the
diagnostic asked twice -> the game's own up / down got "no". Left / right never applied (R34): "input allowed" was
checked AFTER the handler, which by then answers no. Fix: diagnostic removed; allowed read before the handler,
recorded press applied after.
R36 result: the sensitivity changed - but only while hovering Crouch Toggle. Cause: the list's highlighted-row number
(+62) counts 2 rows this version never shows: Crouch Toggle (7th on screen) = 8, the game's Restore to Defaults = 9
(the handler's "row 9" case), ours = 10. Fix: kControlsFirstRow = 10. The handler's left / right table covers rows 2-8
only, so on row 10 the game doesn't ask: we ask 39 / 40 ourselves, once each, before the handler (with "allowed").
R37 result (17:47): Mouse Sensitivity in OPTIONS > CONTROLS works on its own row, Crouch Toggle unaffected - DONE.
Remaining from the user's list: aspect ratio (game hooks: frame size, FOV, widescreen flag, presenter; restart).
## Aspect ratio (2026-12-03 17:48)
rex/src/aspect_ratio.cpp: aspect_ratio = 4:3 / 5:4 / 3:2 / 16:10 / 16:9 (default) / 21:9, row "Aspect Ratio (restart)"
in OPTIONS > DISPLAY, saved in saintsrow_options.txt, captured at OnPreSetup for the session. Frame: sub_8263D8D8
{+0 w, +4 h, +16 aspect} -> width round(720 * ratio / 16) * 16 (4:3 960, 21:9 1680) and the aspect; tiling.cpp widens
the single-pass rect (x2 1280 -> that width). FOV: after sub_8210A860, f1 = atan(tan(fov*to_rad) * ratio*3/4)*from_rad
(camera 0x827D9778 +188; not when byte 0x8370D991 set). Widescreen flag 0x8370D672 = 0 below 16:10 (every frame).
Window shape: SDK patch 0006 present_aspect_x / _y in d3d12 command_processor (was always the video mode, pinned
1280x720) - set through REX_PRESENT_ASPECT_X/Y env vars at start-up. EDRAM: 21:9 is the widest (9.7 MB one pass).
R38: test 21:9 and 4:3 (restart after choosing): frame shape, black bars, field of view, HUD, menus, shadows.
R39: 21:9 crashed ~3 s after start (null read of guest 0xA8) with the frame widened to 1680. Now the frame stays
1280 x 720; only the camera aspect (+16) and field of view change, and the window stretches it (HUD is stretched too).
R40: Aspect ratio live + Auto. sub_8263D8D8 stores (width/height)/aspect at +16 of the view object from sub_8263D818;
we keep that object and rewrite +16 when the shape changes, with present_aspect_x/_y (cvars, read every frame) and the
field of view. "Auto" (new default) = the shape of the monitor the game window is on (checked twice a second). 32:9
added (no buffer change any more). Theory to test: the camera reads +16 every frame (if not, live changes would only
fix the window shape and field of view until a restart).
## R41 (2026-12-03): cutscene blur resumed - user: "I believe it's a depth of field issue"
Game debug strings (image 0x82044A04..): fb_blur / fb_dof toggle Fb_params_sim.active_fb_effects[FB_FULLSCREEN_BLUR /
FB_DOF_BLUR]; handler sub_8217F360 -> Fb_params_sim = 0x838B4AD8, +177 full-screen blur, +178 depth of field.
New: cvar depth_of_field (default off, OPTIONS > DISPLAY "Depth of Field", saved) holds +178 at 0 every frame; every
change of +177 / +178 is logged with the floats +96..+136. Test: first cutscene with Off (sharp = DOF confirmed),
then On (blur back) - the log lines show what the cutscene sets. If DOF confirmed, the real fix is the depth input the
DOF pass reads (focal depths vs our depth values) - next step after this.
R41 result: still blurred with Off - but the log shows the cutscene sets +178 = 1 EVERY frame (focal 2.4 / 4.8 /
23.15 / 27.78 m), so the end-of-frame clear came too late: inconclusive, not a disproof. Setter found: sub_8210AE80
(cutscene camera; writes +104..+124 and +178 = 1 at 0x838B4AD8). R42: hooked, +178 cleared right after it runs.
If still blurred with this -> not depth of field (look at +177 full-screen blur / another pass).
R42 result: CONFIRMED depth of field - sharp with Off, blurred with On. Off is the working fix (saved option).
R43: RenderDoc capture of a blurred cutscene frame (DOF On); tools/renderdoc_dump.py (run in RenderDoc's Python
shell) writes renderdoc_dump\dump.txt (every pass, its targets / inputs, min-max of depth-like inputs) + PNGs of the
last 40 passes' inputs and outputs, next to the saved capture.
R43 result: the F12 capture held only the presenter's copy to the screen (1 draw) - the window presents more often
than the game draws. Added F9 (renderdoc_capture.cpp): RenderDoc in-app API Start/EndFrameCapture over 3 game frames.
R44: F9 capture works (5084 steps, 3 frames). No depth-format (R32_FLOAT) texture is read anywhere -> the game does
not sample a resolved depth buffer; depth of field probably reads depth packed in a colour image. Late passes read
2560x1440 RGBA8 images 54025 / 54040 / 54041 (ps6769, ps6733, ps7431). tools/renderdoc_dump2.py saves them with alpha.
R45 (F9 capture, renderdoc_dump2): depth of field chain - CoC pass (ps6769/6780) reads the scene, a bright image and
a FULL-RES image that is ONE FLAT GREY (0x80) - the depth-bucket mask. It is made by ~25 one-vertex full-screen draws
(ps4774) with the scene depth bound + depth test, then resolved. Uniform result = the depth test treats every pixel
alike -> CoC uniform -> whole frame blurred. Saints Reborn notes agree effects read depth through masks (their 4x
pre-pass 0E93C000), not depth textures (no R32 depth texture is read anywhere). R46 test: render_target_path_d3d12=rov
(depth test in the shader, exact). Sharp -> RTV-path depth bug for these draws; blurred -> their position / depth.
R46 result: ROV still blurred (not the RTV depth path). User: it worked in an EARLY ReXGlue build. Early build
6ad3b69 (no settings file = scale 1, shadow 960): sharp cutscenes AND tree shadows. Current main with
--resolution_scale=1 --shadow_map_size=960: sharp + tree shadows. So EITHER scale > 1 (Stock run) OR shadow > 960
(R16) breaks both. Common link: sub_821826B8 gives the shadow map texture (+8, memory +4) the SAME memory as screen
texture 3 (+76). R47: shadow_own_memory (default on) - the shadow map gets its own block from the game's allocator
(pool 0x827DD558) in the sub_8265A180 hook at 0x821828E0. Plus OPTIONS > DISPLAY "Resolution (restart)"
(resolution_scale 1/2/3, saved in saintsrow_options.txt). Test at scale 2 + shadow 1440 + DOF on.
R47 result: still blurred, no tree shadows. Log: "own block 00000000 ... instead of the shared 00000000" - the game's
pool returned 0 for BOTH: the R11 enlargement (8.3 MB at 1440) exceeds the pool, so the shared buffer (screen image 4
AND the shadow map) has had NO memory whenever shadow_map_size > 960. That explains the 1440 half. R48: shadow map
block from the SDK's physical system heap (4 KB aligned); the pool request is no longer enlarged (with
shadow_own_memory). The scale-2 half (Stock run, 960) may be a separate cause - check after this.
R48 result: FIXED - sharp cutscenes with normal depth of field and tree shadows, at resolution_scale 2 + shadow 1440.
Cause: R11's enlarged pool request (bigger shadow map) failed -> shadow map + screen image 4 had address 0. (The R19
-Stock blur at 960 is unexplained but no longer reproduces.) Depth of Field option default back to On.
R49 (user chose the live switch over auto-restart): SDK patch 0007 - D3D12CommandProcessor::ApplyResolutionScaleChange,
called at the end of IssueSwap (no submission open): when resolution_scale differs from the texture cache's scale it
awaits the GPU, rebuilds render target cache -> texture cache -> pipeline cache (as SetupContext) and reloads the
shader storage (root / title id saved in InitializeShaderStorage). BeginSubmission already resets all bindings.
Expected: a short pause and a frame or two of wrong picture (resolved images and the EDRAM start empty). Menu row
"Resolution" (no restart).
R49 result: live 2x <-> 1x works both ways; ANY live switch TO 3x hung the GPU (DEVICE_HUNG ~3-5 s later; 6.4 s of
first-time 3x pipeline builds before it). Starting at 3x works. R50: patch 0007 also releases completed work's
resources (CheckSubmissionFence) and the destroyed caches' deferred deletions before building the new caches.
1080p not offered: the SDK's scale is a whole number per axis (1280 x 1.5 = 1920 isn't possible). Labels 720p / 1440p / 4K.
R50 result: 4K reached live, but 4K -> 720p hung the GPU ~3 s later and 720p -> 1440p showed corruption. User:
revert to restart. Patch 0007 removed; row "Resolution (Requires Restart)" (720p / 1440p / 4K), saved for next start.
## Frame-rate dips, round 2 (2026-12-03 21:45, user: polish before friends test)
Known: CPU-bound (R26). Saints Reborn's runtime CPU items: per-thread guest interrupt locks, native memcpy/memset,
packfile RAM cache, real occlusion queries. R51: per-thread guest locks - the generated header's REX_ENTER/LEAVE/
CHECK_GLOBAL_LOCK used one global mutex (mfmsr locked/unlocked it each time) in 112 game functions incl. the job
system (sub_826370B0). rex_setup.ps1 rewrites saintsrow_pch.h (before the build; again after it if codegen ran);
REX_GUEST_GLOBAL_LOCK=1 = old behaviour (A/B). One full recompile. Measure: fps log lines in the same crowd / downtown
route vs before (frames over 20 ms).
R51 result: user "felt smoother"; header change confirmed in the build. No A/B run, numbers similar to earlier routes
(~3 % of frames > 20 ms in busy stretches) - kept. Still 3 x ~2005 ms frames per session (fixed moments).
R52: wait_spin.cpp (Saints Reborn's measured spin-then-block): WaitForSingleObject sub_827174E8 hooked; poll for
wait_spin_kick_us (100) at 0x821894DC, wait_spin_join_us (100) at 0x82637174, wait_spin_worker_us (0) at 0x82636958
before blocking. A/B: -GameArgs '--wait_spin_kick_us=0','--wait_spin_join_us=0'. Log: "wait spin ... won / blocked".
R52 result (A/B, same route): spin on 100.9 fps / 1.05 % > 20 ms, off 98.0 / 1.17 % - a tie; user felt off smoother;
job-join spin won only 1 in 3. R53: join spin default 0, kick spin 100 stays. Both runs ~1 % slow frames (was ~3 %).
The 3 x ~2005 ms freezes coincide with cutscene starts (DOF switches on within 1 s). R53: every game wait / sleep
wrapper timed (sub_8271BEF0 sleep, 82716408 / 82717030 / 8271C2E8 / 8275AFC0, D3D 825DF548 / 825DF970 / 825E28E0,
8260CAD8 / 8260CBA0 / 8260D180); waits > long_wait_log_ms (500) logged with caller and arguments.
R53 result: each ~2 s freeze = main thread Sleep(2000 - elapsed) from 0x821F7F38 in sub_821F7640, after its loading
poll (sub_82103F08) finished: a 2 s minimum load time (1292 / 1658 / 1802 ms pads this run). Other long waits in the
log are idle threads (job workers 82636930 / 82636958, 8250BC4C) - normal. R54: Sleep wrapper sub_82716020 skips
the pad when called from 0x821F7F38 (skip_min_load_time, default on).
R54 result: 3 pads skipped (1322 / 1749 / 1855 ms), no 2 s frames, 0.35 % frames > 20 ms; user: smooth.
R55 (user: do the packfile cache + occlusion queries): evidence first. (a) The SDK hands reads straight to Windows,
whose file cache already holds repeated reads in RAM - a cache would only save syscall overhead, not first reads.
ReadFile (sub_82716408) now timed: 10 s stats (reads, MB, total / longest ms, main-thread share). (b) v0.10 ALREADY
does host occlusion queries (occlusion_query_enable, default on) but DisableHostOcclusionQueries() silently falls
back to "all visible" for the rest of the session; SDK patch 0007 logs when that happens.
R55 results: file reads tiny (5-50 ms per 10 s, almost all off the main thread) -> no packfile cache. Occlusion
queries switched off 11 s into the session. Upper-bound test (fake 0 = all hidden): 98.3 vs 95.3 fps, downtown 64.9 vs
63.0 - no real performance in queries. But "all visible" = distant light flares through buildings (user saw it).
R56 (user: option 3, do it properly): SDK patch 0007 (replaces the log-only one) - async occlusion queries:
- cause of the switch-off: EndSubmission closed the open query (D3D12 queries can't span command lists), so the
  guest's END found none and DisableHostOcclusionQueries ran. Now a guest query spans submissions as "parts" (end
  part in EndSubmission, reopen in BeginSubmission), results summed.
- no per-query GPU wait: parts are resolved to the readback buffer; results written to guest memory when their
  submission completes (CheckSubmissionFence -> WriteCompletedOcclusionQueries), like the real GPU.
- begin while open -> finish the open one; unmatched end / null address -> fallback, never switch off.
- OnPrimaryBufferEnd awaits pending results so a guest that waits on one can't deadlock.
Log: "... occlusion query results written asynchronously (N hidden)" every 4096.
R56 result: queries worked (365k results, ~90 % hidden) but fps 95 -> 72 and 17 % frames > 20 ms (the per-kick
await in OnPrimaryBufferEnd, ~700 queries/s), and flares STILL showed through buildings - so those flares aren't
caused by "all visible" answers (maybe distant buildings aren't in the depth buffer when flares are tested; could be
original behaviour). Patch 0007 removed (back to the SDK's own handling).
R56 user: leave the flares. R57 (user: copy Saints Reborn's key layout): their layout is context-dependent (own input
layer, not SDK binds). kbm_layout.cpp hooks sub_827166D0 (XInputGetState -> XamInputGetState) and merges keys into
the state by context (front end / pause / creator / cutscene / on foot / vehicle, their addresses); SDK keybinds
cleared; packet number advanced when keys change. kbm_layout = classic restores the old fixed binds. Not ported:
1-7 weapon slots, mouse weapon wheel, mouse on the pause map, taxi / subway map controls.
R58 (user: Tab didn't open the map; add 1-7 weapon slots, mouse weapon wheel, mouse on the map). Saints Row 1 has no
map button (Back unused; the map is the pause menu's first page) -> Tab = Start in play, B in the pause menu.
Mouse shared: mouse_camera.cpp MouseReadDelta; the camera skips it while kbm_layout uses it (Q wheel / pause map);
wheel open: camera turn input zeroed. Hooks (Saints Reborn facts): wheel open / close sub_8229DA78 / 8229DD58 with
pause_on_weapon_switch 0x8370DED5 = 0, update sub_8229DFB0 reads the right stick (mouse pointer) in the left's place
(stick block 0x83710690); 1-7 -> after player controls sub_8216A038: sub_8229CD70 fills slots 0x82FFE658, slot index
0x8370DE98, then the close. Pause map: mouse speed -> left stick. Not ported: wheel zoom, taxi / subway maps.
R58 result: 1-7, Tab map, Q wheel with mouse all work. Bug: in a vehicle the map couldn't be navigated and W picked
a waypoint (vehicle keys: W = A). R59: Context::kMap = in a vehicle + a game screen up (0x839E0DF8 / 0x839E0FB0 /
0x82FFE434 / 0x82FFE43C) + gameplay camera idle > 200 ms (mouse_camera.cpp CameraIdleMs) - Saints Reborn's
map_screen test; pause-menu controls (W / S stick, mouse pans, click = A, Esc / Tab = B).
R59 result: map while driving fixed. R60 (user: wheel zoom + taxi / subway maps, then button prompts): mouse wheel via
the app's OnMouseWheel (WindowInputListener) -> kbm_layout KbmAddMouseWheel: right stick +-32767 for 90 ms in the
pause map / kMap (up = zoom in). Taxi / subway maps open while in the vehicle -> already Context::kMap (R59).
R61 button prompts: tools/kbm_glyphs/kbm_glyphs.cpp (built + run by rex_setup.ps1 with cl; stb_image from the SDK
for zlib - the game's streams lack a final block, so 03 00 is appended) reads interface-backend / px_base /
px_pause_menu_base pegs and the px_thin fonts from the player's packfiles, draws our own keycap / mouse / arrow
pictures (4x supersampled, 5x7 pixel font) per context (menus, foot, vehicle, creator), re-encodes DXT3/5 blocks ->
kbm_glyphs.bin next to the exe (never committed). Tested here on the user's packfiles: 27 textures, 842 KB, preview
looked right. rex/src/kbm_glyphs.cpp: background thread finds the textures in physical memory (3 views, VirtualQuery)
and writes the wanted version, then TriggerPhysicalMemoryCallbacks; device = last used (kbm_layout.cpp hook).

## R62 - pause menu tabs and sub-menus keep the menu keys
- The pause screen (0x82FFB84C) is only the active screen on the pause menu's first page; its tabs and sub-menus
  put other screens up, so the layout fell back to on foot after ~0.7 s (log 096): Q / E weren't LT / RT and the
  tab prompts kept the Xbox LT / RT pictures (the on-foot picture set had no tab entries).
- Fix: on foot, a game screen up with the gameplay camera idle > 200 ms (or the paused flag 0x8370DAE4 set) is the
  pause menu, the same test the in-vehicle map uses. The tab pictures are Q / E in every picture set.

## R63 - optimisation (user: "optimise the game a bit more")
Logs 095 / 096: menus / calm areas 100-150 fps, outdoors on foot 72-96, driving 56-75 with up to 23 % of frames
over 20 ms. Known since R26: CPU-bound. Two changes:
- native_crt.cpp: the game's memset sub_82702DD0 / memcpy sub_82702900 (both checked in our generated code) run as
  host memset / memmove (Saints Reborn's item; native_crt = false for the A/B). Ranges crossing 0xE0000000 or
  touching 0x7F000000-0x7FFFFFFF (GPU registers) go to the originals.
- profiler.cpp + profiler_win.cpp: our own sampling profiler (profile_log, off by default): every 4 ms each thread's
  RIP -> game function via PPCFuncMappings (sorted by host address) or module; every 10 s the log lists busy
  threads with their top functions and the top game functions overall. Evidence for the next step (no guessing).
Test run: .\rex_test.ps1 -GameArgs '--profile_log=true' - drive around downtown for a few minutes.
R63 result (log 098, profile on; user: "smoother by a few fps"): every slow stretch (55-85 fps, driving / downtown)
has the SDK's GPU command thread ("GPU Commands", rexgpu-xenos.dll ~60-70 %, NVIDIA driver ~8 %, rexruntime ~8 %)
91-94 % busy while the game's main thread spends 20-33 % in sub_825DAA80 - the game's D3D "wait for the GPU" spin
(delay loop, reads the ring read pointer at device+10768). Fast stretches (114-120 fps at the 120 cap): command thread
39-55 %. => The bottleneck is the SDK's single GPU command thread translating the game's GPU commands, not game code.
Other finds: our button-prompt scan thread 6-11 % of a core (16 scattered reads per 4 KB page over 3 x 512 MB every
5 s); SDK TimerQueue thread 11-17 %; job threads 822447B0 / 82232D48 up to ~13 % each (not limiting).
R63b: (1) SDK built with our flags (rex_setup.ps1 $SdkFlags): -march=x86-64-v3 (was v2) -ffp-contract=off, plus
debug symbols (-g -gcodeview -> PDBs); profiler_win.cpp names SDK positions with DbgHelp (SymFromAddr), so the next
profile shows which command-thread functions cost the time. Full SDK rebuild (stamp includes the flags). (2) Prompt
scan: a cheap 8-byte prefilter (+0x40) before hashing a page; periodic scan every 10 s.
R63b result (log 100; user: "felt smoother"): SDK symbols work. Still the same limit (GPU command thread 89-93 % in
the slow stretches). Its time, named: CommandProcessor::WriteRegister ~9 %, D3D12CommandProcessor::WriteRegister ~7 %,
RegisterFile::GetRegisterInfo ~10 % (!), UpdateBindings ~5 %, ExecutePacketType0 ~3 %, NVIDIA driver ~8 %.
R64: SDK patch 0007 (src/graphics/command_processor.cpp): (1) WriteRegister looked every register write up in
GetRegisterInfo (a switch over all registers with a guarded static per case) only for a debug message - now a
table built once; (2) type-0 packets with consecutive registers use WriteRegisterRangeFromRing, so the D3D12
command processor's range path copies shader / fetch constant blocks at once (as Xenia canary does) instead of one
virtual WriteRegister per register. Same register results; patch change -> SDK rebuild.
R64 result (log 101; user: "a lot smoother", ~3 micro-stutters): register-write cost gone (WriteRegister +
GetRegisterInfo ~26 % -> ~2.5 % of the command thread). Driving 84-100 fps (was 53-67), frames > 20 ms while driving
3-21 per 10 s (was 100-190). Command thread still ~87 % busy in the slow stretches, now spread out: NVIDIA driver
~13 %, UpdateBindings ~6.5 %, vcruntime (memcpy) ~5 %, IssueDraw ~3 %, GetGuestTextureLayout ~2.8 %,
UpdateSystemConstantValues ~2 %. Next candidates if wanted: cache GetGuestTextureLayout; look at UpdateBindings.

## R65 - tidy-up and test build for friends (user: "tidy up the code ... package it up so my friends can test")
Removed: the old XenonRecomp phase (runtime/, recomp/, patches/, setup/test/step scripts, FINDINGS.md, old tools),
RenderDoc capture (renderdoc_capture.cpp, dump scripts), diagnostic logging (wait timing / ReadFile stats in
wait_spin.cpp, "menu row" log, depth-of-field logs). Notes moved to docs/. Kept: fps log, layout / prompt changes,
profiler (off by default).
Added: package.ps1 -> dist\\SaintsRowPC-test-<date>-<commit>.zip (exe, SDK DLLs, default saintsrow.toml,
tools\\kbm_glyphs.exe, Play.bat / play.ps1, "Report a problem.bat" / report.ps1, README.txt, notices, version.txt).
play.ps1: AVX2 + VC++ runtime checks, asks for the tester's game folder once (game_folder.txt), makes kbm_glyphs.bin,
starts the exe with --game_data_root. report.ps1: Notepad description + newest 3 logs + settings + PC details ->
zip on the Desktop. .github/ISSUE_TEMPLATE/bug_report.md for GitHub reports.

## R66 - easier install for non-technical testers
- package.ps1 copies the Microsoft C++ runtime DLLs (VS VC\Redist\MSVC\<newest>\x64\Microsoft.VC14x.CRT) next to the
  exe: no Visual C++ Redistributable install (play.ps1 still offers it if they're missing).
- play.ps1 first start: refuses to run from inside the zip (Play.bat checks too, with a message), Unblock-File on the
  folder (no "downloaded from the internet" prompts for the exe), AVX2 check, then one file picker that takes the
  game's disc image (.iso) or default.xex. An .iso is copied out with our own Xbox DVD file system reader (C# via
  Add-Type: volume descriptor "MICROSOFT*XBOX*MEDIA" at +0x10000 from the partition start - 0 / 0xFD90000 XGD2 /
  0x2080000 XGD3 / 0x18300000 XGD1; directory entries = binary tree of left / right (4-byte units), sector, size,
  attributes, name) into .\game, with a free-space check and progress. Offers a Desktop shortcut (minimised window,
  exe icon). Untested on a real image here (no C# compiler in the workspace).
- README.txt: a 4-step quick start at the top.

## R67 - lights / flares / car lights through buildings
Two causes of "always visible": (1) SDK stock queries gave up after ~11 s ("all visible"); our R56 attempt waited on
the GPU per kick (fps 95 -> 72). (2) The game's GetData (sub_825D4748) returns 1 sample visible without reading the
result when device byte +10809 bit 0x02 ("direct" mode) is set - likely why R56's real results changed nothing.
Fix: occlusion.cpp runs GetData with that bit cleared for type-9 queries (real_occlusion cvar; log every 20000
results: hidden / not ready / shortcut-bit counts). SDK patch 0008: begin zeroes the begin block (game computes
end - begin), end resolves the query and queues it; PollOcclusionQueries (on ZPD events and OnPrimaryBufferEnd)
writes results once their submission completed - no waiting; OnPrimaryBufferEnd doesn't end a submission while a
query is open; unmatched / out-of-slot queries report visible instead of switching host queries off.

## R68 - Medium shadows (user test downtown, heavy spot: high 54-75 fps, low 70-95, off 80-120; high with
shadow_map_size=960: ~90s, "a little lower quality - use it for medium")
shadows = high / medium / low / off (r_shadows 2 / 2 / 3 / 0). The map size is fixed at start-up from that choice:
high = shadow_map_size (1440), others = the game's 960 (the texture is made once; viewport / scissor / resolve must
match it), so high <-> others takes effect after a restart. Default "medium" (cvar and saintsrow.default.toml);
OPTIONS > DISPLAY row Off / Low / Medium / High; F7 cycles high -> medium -> low -> off.

## R69 - review step 1: quick fixes (user: "lets create a plan and start with step 1"; roadmap in docs/ROADMAP.md)
- Hitches: SDK v0.10 PipelineCache::EndSubmission waited for pipelines still compiling (100-300 ms) even with
  async_shader_compilation - logs 108-112: new pipelines per session 70 / 35 / 134 / 20, hitch windows >90 ms
  10 / 6 / 8 / 3. SDK patch 0009 = backport of ReXGlue v0.13 (55b0e8cc): no wait when async is on (IssueDraw
  already skips draws whose pipeline isn't ready), per-call ucode disassembly buffer for thread safety.
- Timer thread: TimerQueue spun in a disruptorplus spin_wait_strategy (14-15% of a core in the profiles). SDK patch
  0010 (Windows): poll the ring, then sleep on a high-resolution waitable timer until the next due time (at most
  1 ms). Idea from Saints Reborn; v0.14 uses a condition variable.
- Unknown calls: InvalidFunctionTrap was REX_FATAL. SDK patch 0011: log the address once and return 0 (Saints
  Reborn does the same); invalid_call_fatal=true restores the old stop.
- Game version: package.ps1 writes game_version.txt (SHA-1 of rex\assets\default.xex); play.ps1 compares the
  player's default.xex and asks before starting a different version (logs\game_version_ok.txt remembers a yes);
  report.ps1 adds "Game version: matches / DIFFERENT" to pc.txt.
- Laptops: the SDK exports NvOptimusEnablement / AmdPowerXpressRequestHighPerformance from rexgpu-xenos.dll, where
  drivers ignore them, and takes the first D3D12 adapter (often the integrated chip). gpu_select_win.cpp exports
  them from saintsrow.exe and, if d3d12_adapter is -1, points it at the hardware adapter with the most dedicated
  video memory (logged when there is more than one chip).
- Anti-Aliasing row (Off / FXAA / FXAA Strong = swap_post_effect none / fxaa / fxaa_extreme), saved in
  saintsrow_options.txt. SDK patch 0012 makes it live: a change callback calls SetDesiredSwapPostEffect (both FXAA
  pipelines are made at start-up; the effect switches between frames).
- Sharpening (present_effect cas / fsr) parked: in v0.10 those exist only when the SDK is built with its optional,
  experimental FidelityFX part (REXGLUE_ENABLE_FIDELITYFX, off). Revisit with the v0.14 decision.
- Test 1 (log 116, 17 Dec, ~5 min driving, shadows high, resolution 2x - same settings as logs 107-109): after
  loading in no 10 s window with a frame over 100 ms (107: 5, 108: 6 in ~5-6 min), but only 6 pipelines were
  compiled (cache file 545107D1.rtv.d3d12.xpso = 12-byte header + 72-byte records: 3157 -> 3163), so it said little
  about 0009. 303 ms frame right after loading in (earlier runs 70-135 ms there). Graphics: "2 Direct3D 12 chips -
  the first, NVIDIA GeForce RTX 5070, is already the faster one" (the CPU's own graphics is the second).
- Test 2 (log 117, ~9.5 min after loading in, profile on; cache NOT emptied - 3163 loaded): 51 new pipelines
  (-> 3214). Windows with a frame over 100 ms: 3-4 (0.3-0.4/min; 107/108: ~1/min with 35 / 23 compiles); 50-100 ms:
  6 (0.6/min). The driver's compile threads ("D3D Background Thread") were busy in 2 windows, neither with a big
  hitch => compile hitches gone (0009 works). The remaining big ones (120, 337, 242 ms) have the main thread 80-84 %
  busy in sub_825DAA80 (the game's "wait for the GPU" spin) while the GPU command thread shows nothing special -
  theory: the command thread blocked (texture creation / upload in the driver, or a GPU wait) as a new area streams
  in. Parked for step 4 (texture work).
- 0010 did NOT work: TimerQueue still 13-31 % busy. The thread isn't idle on Windows either - it runs the guest's
  1 ms time stamp timer (HighResolutionTimer in include/rex/thread.h -> QueueTimerRecurring; xboxkrnl_module.cpp).
  Cause: the "look for new items" call, wait_until_published with a past timeout, spins 4092 pause instructions
  (spin_wait 4 << 0..9) before it checks the timeout - every loop, ~1000 times a second. Fix: last_published_after
  (no waiting) instead.
- FXAA row: changes registered and saved (log: "options: Anti-Aliasing = FXAA ... FXAA (Strong)", saintsrow_options
  swap_post_effect=fxaa_extreme), but the user reports step 4 couldn't be done. 0012 now logs "swap_post_effect
  changed to ... while running" (callback) and "Swap post effect in use: ..." (the picture's actual effect, D3D12
  command processor) so the next log shows where it stops.
- Test 3 (log 118, ~7.5 min after loading in, profile on, second 0010): TimerQueue under 5 % in all 47 profile
  windows (log 117: listed in 55 of 59, 13-31 %). FXAA: "Swap post effect in use" follows every OPTIONS change within
  ~15 ms; user at 1440p with resolution 2x: "I don't really see a difference" (expected - the 2560x1440 picture is
  already smooth; FXAA matters more at 1x). Driving: 103 fps average (117: 92), frames over 20 ms 7/min (117: 24),
  50-100 ms windows 2, over 100 ms 1 (126 ms) - some of that may be the route. Step 1 done.

## R70 - roadmap step 2: zero page + true widescreen (user: "Okay lets do step 2")
- null_page.cpp (null_page_zeros, default on): guest 0x00000000-0x00FFFFFF reads as zeros instead of crashing, as
  Saints Reborn does (they VirtualAlloc the host pages directly and re-commit from an exception handler). Ours goes
  through the SDK: protect_zero = false (OnPreSetup; Memory::Initialize then commits the first 64 KB read / write
  instead of no access) and BaseHeap::AllocFixed of 0x00010000-0x00FFFFFF in 64 KB pieces (OnPreLaunchModule, before
  any game code). Only the game's own 4 KB-page allocations use the bottom of that heap (SystemHeapAlloc uses its
  top 256 MB), so they now start at 0x01000000. Near-null WRITES don't crash either: the range is checked 64 KB per
  frame and the first non-zero byte per 64 KB is logged (up to 16).
- True widescreen (wide_frame, default on, needs single_pass_rendering): at start-up a shape other than 16:9 sets the
  frame width = round(720 * ratio / 16) * 16, at most 1680 (EDRAM: 21:9 colour + depth = 945 + 945 tiles of 2048);
  sub_8263D8D8 gets that width instead of 1280 (pixel shape 1), tiling.cpp gives every 1280-wide render config the
  same width - the 1x single-tile ones too (R38 skipped those; Saints Reborn widens them - theory for R39's crash).
  The window shows the chosen shape (0006); later live changes stretch the start-up frame until a restart.
- Test (16:9 monitor): normal start (nothing should change; log "null page: ... read as zeros"), then Aspect Ratio
  21:9 + restart: real 1680x720 frame letterboxed - starts? picture not stretched? HUD? menus, cutscene, driving.
- R70 result (logs 119-121): zero page fine (255 of 255 x 64 KB, no near-null writes logged, normal 16:9 session
  unchanged). 21:9 (frame 1680x720): no crash this time, but every scene resolve fails - 11220 x "Resolve region
  0 <= x < 1680 is outside the surface pitch 0" + "PM4_DRAW_INDX_2 ... Failed in backend (edram_mode=6)" - so the
  3D picture is black, the HUD shows on top (user: "the hud appears but the game itself is a black screen with
  audio", menus only cover a corner). RB_SURFACE_INFO pitch 0 comes from the game. Theory: an object it creates for
  the frame is missing at 1680 wide (R39's crash read +0xA8 of a null pointer on the main thread ~3 s in, while the
  frame buffers are made; the zero page now turns that into pitch 0). wide_frame is now OFF by default (with Auto a
  non-16:9 monitor would get the black picture). Parked. Next step if resumed: wide_frame + null_page_zeros off +
  an exception handler that names the guest function reading 0xA8 (profiler's address -> function map).



## R71 - roadmap step 3: play-test list (user: "lets park it for now ... lets move onto step 3")
- Saints Reborn issue pages #66 / #70 / #74 / #85 / #9 couldn't be read (fetch service limit); #93 could: NPC voices
  go silent when the camera turns away - 5.1 with the rear channels dropped. Ours: SDL output folds 5.1 to stereo
  (rex/audio/downmix.h StereoFold: centre and surround -3 dB) - should be fine.
- #96 taxi / subway map and #9 pop-ups: Saints Reborn's fixes are in their kbm.cpp (ee4a61e). Ours already has the
  map one (Context::kMap); pop-ups use our state-based contexts (a game screen up = Esc is B, Enter A, M Start).
- #66 glasses without lenses - theory: CONSTANT_ALPHA / ONE_MINUS_CONSTANT_ALPHA colour factors map to D3D12's
  BLEND_FACTOR, which uses the constant's RGB (pipeline_cache.cpp kBlendFactorMap 14 / 15). SDK patch 0013 backports
  ReXGlue v0.14 551f550d's fallback: when colour blending on the bound, written targets uses the constant alpha and
  not the constant colour, the blend constant's RGB = its alpha (UpdateFixedFunctionState). No new D3D12 features.
- R71 result (user, 17 Dec): "everything seems okay" - glasses lenses now show, but Johnny Gat's flicker in and out
  during cutscenes (theory: some cutscene draws of the lenses use another blend state, or both constant colour and
  alpha, where 0013 doesn't apply). Parked. Reinforcements (#74) and shop doors (#70): when reached.


## R72 - roadmap step 4: ReXGlue SDK v0.10.0 -> v0.15.0 (user: "check for an update on rexglue ... implement it")
- Latest release: v0.15.0, 13 Dec 2026, commit 0a5135fa (718 commits after v0.10.0). The unreleased development
  branch isn't used. Branch rexglue-0.15; main stays on v0.10 until the PC test. Nothing is shared between the two
  builds: ..\rex-sdk-0.15, rex\out\build-v15, rex\out\generated-v15; the shader cache is Documents\saintsrow\cache15.
  main's saintsrow_options.txt is copied over once.
- Saves, the game's own settings and achievements stay in Documents\saintsrow and both builds use them: compared the
  code of both SDKs - same folders (profile B13EBABEBABEBABE), same file formats. To be safe, rex_setup.ps1 makes one
  copy before the first start: Documents\saintsrow\saves before SDK v0.15.
- Compiler: v0.15 needs Clang 22+ on Windows (its own releases: LLVM 22.1.8); Visual Studio 2022 has 19.
  rex_setup.ps1 looks in Program Files\LLVM, Visual Studio and PATH, and stops with the winget line if there is none.
  The PC already had LLVM 23: the whole SDK and game build with 23.1.8 here too, without a single warning.
- Our code: most of what depends on the SDK is in rex/src/sdk.h (settings, hooks, game calls, memory). Settings
  now have sections (saintsrow.*, gpu.xenos.*, ui.*); the old flat names still work (settings.cpp, "is now" lines in
  the log). Order, low to high: SDK default, ours, saintsrow.toml, saintsrow_options.txt, command line, in-game menu.
- SDK patches, 13 -> 8. Kept: 0001 white unbound textures, 0002 7e3 clamp, 0003 float24 depth, 0008 occlusion
  queries without waiting, 0011 unknown calls return 0, 0012 live FXAA. Gone: 0004 (log noise), 0005 (modifier keys),
  0006 (now gpu.xenos.present_aspect), 0007 (bulk register writes), 0009 (no wait for shader compiles), 0010 (timer
  thread), 0013 (constant alpha) - v0.15 has its own; and the per-thread guest lock edit (v0.15 has no lock at all).
  New: 0014, below, and 0015 (a warning only a newer compiler gives doesn't stop the SDK's build).
- Freeze found and fixed (0014): about 1 start in 20 here stopped on a black screen after the intro logos, where the
  game closes its first audio engine (sub_8260C5F8) and opens the next. XAudioUnregisterRenderDriverClient returned
  while the audio callback (sub_8260D180) still ran; the game's audio thread (sub_8260CAD8) then took the "quit"
  signal for one more frame (its busy flag, engine + 300, was still set) and waited forever, and the main thread for
  it. Now the SDK waits for the running callback (at most 1 s). Proof, with a 3 ms test delay in the callback: 12 of
  23 starts froze without the fix, 0 of 16 with it. v0.10, v0.15 and the SDK's development branch (22 Dec) all have
  the bug - worth reporting to ReXGlue. The PC's logs show no sign of it.
- Codegen: v0.15 missed eight functions v0.10 had. Five are 8-byte thunks in object tables (0x82608C98-CB8), now in
  the manifest with their target 0x82608D68; the other three are labels / data. Compared all ~21,570 functions both
  versions have: the same instructions in all but two, and those two are only cut at another place (0x82608D68,
  0x827037D4). The translation differs where v0.15 fixed it: the carry of srad / sraw with large shifts, NaN in packed
  normals, the saturation flag, memory barriers around locks.
- Tested here (Linux, software Vulkan, the real start-up files, stand-ins for the big city files): logos, menu,
  every OPTIONS > DISPLAY row plus Mouse Sensitivity, saved choices at the next start, old toml files, keyboard, clean
  exit. All patched SDK files and all of our sources checked with Clang 22.1.8 for Windows: no new warnings (the SDK
  stopped at any warning until 0015); Clang 23.1.8 says the same for all 40 files only Windows compiles. NOT tested:
  Direct3D 12 at run time, the city, speed.
- Open: here the main menu logs "null page: guest 00000001 = FF - something wrote near address 0". Theory: the
  stand-in city file (AI walkable areas, sub_820E87C8); the audio fix doesn't change it. Logs 119-121 on the PC never
  had it - look for it in the first v0.15 log.
- PC test: same spot downtown (fps against main), a drive (stutters), lights behind buildings, shadows, characters,
  menus, an old save, closing. Good -> merge into main. Bad -> git switch main still runs; fix on the branch.
- Next, only if the test shows it's needed: gpu.xenos.exact_write_invalidation (streaming stutters),
  gpu.d3d12.use_fuzzy_alpha_epsilon (lens flicker), codegen's *_as_local / forward_stack_stores options (CPU time).

## R73 - first v0.15 run on the PC (log 001, 23 Dec; user: "It feels way smoother than version 0.10.0")
- Built in 6 minutes with Clang 23.1.6 (SDK 5, game 1), nothing of note in the build logs. Ran 170 s: menu, on foot,
  a drive, then closed by the player. No error while playing. No near-null write: the one in R72 came from the
  stand-in city file - closed.
- Crash report on closing (ACCESS_VIOLATION in saintsrow.exe reading 0xBE9096F0, just after the title's shutdown): the
  button picture thread (kbm_glyphs.cpp) checks its textures every 100 ms, and v0.15 frees guest memory while the
  program is still up. Fix: SaintsrowApp::OnTitleUnload (game threads stopped, memory still there) takes the thread
  out of guest memory first; the profiler's thread is stopped there too. Reproduced here with the PC's
  kbm_glyphs.bin: 5 of 5 closes crashed before, 0 of 5 after.
- Frame rate in the log (shadows high, 2x, no limit), v0.10 logs 118 / 122 against this one: main menu 114 -> 126 fps
  (the same picture); driving 85 / 89 -> 80, frames over 20 ms 21 / 20 -> 56 a minute. Not a fair comparison: v0.15
  started with an empty shader cache and the routes differ. What feels smoother is probably how evenly frames reach
  the screen (v0.15 presents from its own thread) - a theory, the log doesn't measure it.
- Next run: --saintsrow.profile_log=true, a drive of a few minutes, close it. Shows: closes without a crash report?
  fair frame rates with a warm shader cache; what the GPU command thread and the main thread spend their time on.
- Second run (log 002, 23 Dec, profiler on, 150 s of driving; user: "game felt smooth as usual"): closed with Alt+F4,
  exit code 0, no crash report. Driving 94.8 fps (81-106); v0.10 log 118, also with the profiler: 85.2, log 122: 88.6.
  Frames over 20 ms: 34 a minute (v0.10: 20-21); a frame over 50 ms in 7 of 15 ten-second windows, worst 122 ms.
- Where the time goes while driving: the GPU command thread is still the bottleneck (busy 92%, v0.10 89%, for 11% more
  frames; the main thread waits for it 20% of the time). NVIDIA driver 17%, UpdateBindings 5.3%, memcpy / memcmp 4.6%,
  XXH3 hashing 3.2%, ExecutePacket 3.1%, GetGuestTextureLayout 2.5%, IssueDraw 2.4%, EnableAccessCallbacks 1.8%.
  "Recovered stale physical page protection" 70854 times (about 400 a second): writes to watched pages that another
  thread had just released - cheap each, but part of the same write-watch cost.
- Next: the stutters. gpu.xenos.exact_write_invalidation first (fewer texture reloads for more write faults).
- Merged into main on 23 Dec (user: "yes merge into main and keep sdk 0.10.0 as a backup branch"). Backup: branch
  sdk-0.10 = main before the merge (cbedaec), with its own SDK, build and generated folders. Roll back with
  "git switch sdk-0.10", return with "git switch main".

## R74 - short stutters: less work in the middle of a frame, and a log that names the cause (24 Dec)
- Log 002 looked at again: of the 7 driving windows (10 s each) with a frame over 50 ms, only 3 have more time than
  usual in the NVIDIA driver (22-24% of the GPU command thread instead of 12-16%), and the highest share (28%) belongs
  to a window whose slowest frame took 29 ms. So "the driver makes textures" is a theory for some of the stutters, not
  a finding. The 10 s profile can't show it: a 70 ms frame is 0.7% of a window.
- Changes that take work out of a frame when the city streams in (the theory's part; none is proven on the PC yet):
  - SDK patch 0016: textures come from a few 64 MB heaps. Before, every texture was an allocation of its own from
    Windows, made and freed on the GPU command thread in mid-frame. Off: --gpu.d3d12.texture_heaps=false.
  - 8 GB of video memory or more: texture cache 1024 / 2048 MB instead of 384 / 768, so fewer textures are thrown away
    and made again (--gpu.xenos.texture_cache_memory_limit_soft / _hard), and the graphics card's copy of the
    console's 512 MB is one block from the start instead of 4 MB pieces made when first used
    (--gpu.d3d12.tiled_shared_memory=true for the pieces).
- The log (all of it only with --saintsrow.profile_log=true):
  - SDK patch 0017, gpu.xenos.log_slow_frames_ms (profile_log sets 20): one line per slow frame with what the GPU
    command thread spent it on: waiting for the game, waiting for the GPU, making / dropping / loading textures, adding
    / copying memory, shaders, pipelines, render targets, submitting, frame end, drawing; plus the totals every 10 s to
    compare with. It counts for itself: the SDK's own counters are left out of Release builds.
  - profiler: for the main thread and the GPU command thread the stack comes along, so time in the driver or in Windows
    is listed with the SDK function and the game function that called ("nvwgf2umx.dll < CreateTexture"), and each slow
    frame gets its own lines: what both threads and the busiest others did in it, and how long both really ran.
- Not used for now: gpu.xenos.exact_write_invalidation (the next step of R73). Off: a write by the game throws out the
  256 KB around it, textures in there are loaded again. On: only the 4 KB page, but memory the game writes all the time
  then faults up to 64 times as often, and each fault stops a game thread. The new log has both numbers ("loading
  textures", "write faults") to decide with.
- rex_setup.ps1: also removes the files our patches added before it applies them again. 0016 and 0017 are the first
  with new files; without this, the next change to any patch would have stopped with "already exists".
- Tested here: 0016 with real Direct3D 12 (Wine, software renderer): 3991 textures made, 2876 of them in reused memory,
  720 read back, none wrong; the bookkeeping with 1.2 million random allocations. 0017 in the game (Linux, Vulkan). The
  profiler as a Windows program under Wine: the right callers and shares for a made-up driver, SDK and game, also
  through 40 KB stack frames. All patches on a clean v0.15.0, twice in a row, with the script's own commands. Clang 23
  for Windows: no new warnings. NOT tested: the NVIDIA card.
- PC test: .\rex_test.ps1 -GameArgs '--saintsrow.profile_log=true', about 5 minutes of driving, Alt+F4. Then in the
  log: frames over 20 ms a minute (34 in log 002), and the "slow frame" lines.
