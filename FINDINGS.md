# Findings

What we have learned about the game and our runtime, what was ruled out, and which workarounds are active. Newest first within each section.

## Active workarounds (remove in plan step 4)

| Where | What it does | Why it exists |
| --- | --- | --- |
| `runtime/gpu.cpp`, hook on `sub_825DA380` | Checks the shader-constant lists before upload and logs empty/looping blocks | Diagnostic from the mirror bug; probably removable |
| `runtime/main.cpp`, `GuestIndirectCall` | Skips calls through invalid function pointers (0, 0xFFFFFFFF, 0x0BADF00D) instead of crashing | Keeps runs alive while the causes are found |

Hooks are listed in `runtime/hooks.txt`; `build_exe.ps1` removes the game's own copy of each listed function so the runtime's replacement is used.

## Step 2 audit: virtual GPU vs Xenia (2026-11-26)

Every command handler in `runtime/gpu.cpp` compared with Xenia's `pm4_command_processor_implement.h` and `command_processor.cc`. Fixed to match:

1. Words `0x00000000` and `0x0BADF00D` are one-word fillers. We read `0` as a two-word register write, so the reader lost its place and decoded data as commands (likely source of the register corruption below).
2. Register writes past `0x5003` are ignored (we wrapped them onto real registers).
3. `SET_CONSTANT` / `LOAD_ALU_CONSTANT` with an unknown type are skipped (we wrote them to general registers).
4. `COND_WRITE` checks its condition (we always wrote).
5. `WAIT_REG_MEM` / `COND_WRITE` compare: 0 = never, 7 = always (we had 0 = always).
6. `COHER_STATUS_HOST` (0xA31): a write sets bit 31; a wait on it marks memory coherent (clears it).
7. Added `REG_RMW` (0x21), `REG_TO_MEM` (0x3E), `EVENT_WRITE_CFL` (0x59), `EVENT_WRITE_EXT` (0x5A, fixed extents) and `EVENT_WRITE_ZPD` (0x5B, Xenia's fake occlusion counts).
8. A packet that runs past the end of its command list stops that list.

Xenia source used: xenia-canary `src/xenia/gpu` (shallow clone, 2026-11-26).

## Open problem (plan step 2)

- **Loading runs out of command-buffer objects.** The counter at 0x8370D788 allows 3 hand-outs per frame and is reset by the frame callback `sub_8223C6D0`, which the present routine `sub_8263DE08` calls through shared frame context 0x828399E0 +100.
  - Loading timeline (2026-11-26): during loading the main thread presents about every 15 ms (24 presents in the 250-event window), and the loader thread resets its 6 slots between frames. The first stage that records (17,025 ms) takes objects 2, 3, 4; the next stage gets none.
  - The callback never runs during loading: `sub_82184260` -> `sub_8263D8D8` clears the frame context (`memset` 176 bytes, +100 included) when loading starts, and only the normal game loop (`sub_82185498` -> `sub_8223CF30`) sets it again. So in the game's own design the counter is not reset while loading.
  - So on a real Xbox the loader must not need more than 3 objects during loading. Our run does, probably because of timing or scheduling in our kernel layer (plan step 3). Three theories so far failed (extra objects, waiting for a frame, switching sets); per rule 2, next is the reference.

- Repeatable crash (3 of 3 runs, about 18 s): `sub_825DF708` reads past the end of guest memory while walking command-buffer records; one record's callback is null. Expected to be a consequence of the corruption below; re-test after the audit fixes.

- GPU control registers (scratch address `0x1DD`, scratch mask `0x1DC`, scratch regs `0x578+`, `0xA31`) end up holding floating-point shader data. The CPU-interrupt handshake (`sub_825D3A80`: scratch writes, `WAIT_REG_MEM`, `INTERRUPT`, `WAIT_REG_MEM`, reset to `0x0BADF00D`) then times out. Suspect: a packet handler in `gpu.cpp` writing constants to the wrong register index, or a misparsed packet length.

## Confirmed fixes (keep)

- **Predicated tiling:** type-3 packets with header bit 0 run only when `bin_select & bin_mask` is non-zero (`SET_BIN_MASK/SELECT` 0x50/0x51/0x60-0x63). Without it, progress writes replayed per tile went backwards.
- **`WAIT_REG_MEM` (0x3C)** must actually wait; the interrupt handshake depends on it.
- **CPU interrupts** go to each CPU in the packet's mask, with PCR+0x10C set to that CPU.
- **Physical memory mirror:** 0xA0000000-0xBFFFFFFF and 0xC0000000-0xDFFFFFFF are the same 512 MB (one shared section mapped twice). The 0xE0000000 mirror (+0x1000 offset) is not mapped yet.
- **Thread-local storage:** default.xex TLS header = 64 slots, 0x1E44 bytes of data, initial values at 0x840C0600. Each thread's block must be that size and start with those values.
- **Audio:** one persistent callback thread; unregister waits for an in-flight callback to finish.
- **Ring buffer:** stops at the write pointer even if a packet overshoots.

## Ruled out
- **Handing out extra command-buffer objects** when the game's 8 run out (removed 2026-11-26). A/B: with it on, 4 of 4 runs crashed at about 18 s (null function pointer at 0x821902D8, then `sub_82190268` / `sub_825DF708`); with `--no-workarounds`, no crash but loading stalls. The game ties each object to its table position, so made-up objects break it.

- Physical allocations failing (none fail; `MmAllocatePhysicalMemoryEx` logs failures).
- Reusing the other set of 4 command-buffer objects early (overwrites command lists not yet played; caused register corruption).
- Waiting for the next presented frame during loading (no frame is presented between loader stages).

## Game facts

- Image base 0x82000000, size 0x2160000, entry 0x827178B0; 16,247 functions in .pdata.
- Main loop `sub_82186F08`; loading wait `sub_821888C0` spins on byte 0x829D4F4C (set by the loader `sub_82188FB8`).
- Per-thread D3D device pointer at TLS +7688; present path `sub_8263DE08` calls the frame callback at context +100.

## Step 3 — kernel audit vs Xenia (2026-11-26)
**Change 1: critical sections, spin locks and IRQL now work like Xenia.**
- Before: hidden PC-side locks keyed by address. The game's own lock structs in guest memory never changed
  (lock count stayed -1, owner stayed 0), so any game code that checks a lock inline saw "free" while another
  thread held it, and inline lock fast paths could not cooperate with ours.
- Now: lock count / recursion / owner live in the guest struct (+0x10/+0x14/+0x18), with atomic updates; a
  waiting thread sleeps on the section's own header as an auto-reset event. Spin locks hold the owner's PCR
  address; IRQL is stored at PCR+0x18 and returned to the game.
- Expectation: if the loader's slot resets come from a lock race, the loader stops running out of
  command-buffer objects ("!! command-buffer objects ran out" disappears / loading goes further).
  If nothing changes, keep this anyway (it matches Xenia) and audit waits/timeouts next.
- Test 1 result (19:08): stuck on "starting". Main thread waits forever in RtlEnterCriticalSection on 0xC1010000,
  whose header is not a lock (type 0, never set). With the old hidden locks the contents did not matter.
  Next: logging (rule 2) — reports entering an invalid lock, who initialised it (if anyone) and the memory there.
- Cause found (test 2): the lock address comes from the import slot at 0x8200059C = kernel variable
  **VdHSIOCalibrationLock** (ordinal 0x1C1). Our XEX loader never filled *data* imports (kernel variables);
  the slot still held its import record (0x000101C1, read back as C1010000). The old hidden locks hid this.
  **Change 2:** the loader records data imports; the runtime fills every one at start-up the way Xenia does
  (VdHSIOCalibrationLock = initialised critical section, VdGpuClockInMHz = 500, XboxHardwareInfo, versions,
  KeTimeStampBundle kept updated, object types, etc.) and logs each one ("data import ...").
  build_exe.ps1 now copies patches/xex.cpp into deps when it changes.
  Expectation: no hang on "starting"; also any other code that read a kernel variable now gets real data,
  which may change loading behaviour.
- Test 3 (19:18): 223 "unknown data import" lines. Most type-0 records belong to *functions* (each function
  import has a data record and a thunk). Xenia fills function data slots with 0xDEADC0DE and unimplemented
  variables with 0xD000BEEF|ordinal<<16. Now done the same way; only the 37 real variables get memory.
- Test 4 (19:21): back to the earlier state (600 frames, no crash, objects still run out). The data-import fix
  was a real bug but not the loading cause.
  **Change 3 (waits/sleeps vs Xenia):**
  - Under test: Windows timer resolution set to 1 ms (timeBeginPeriod). The loader resets its slots about
    every 15 ms, which is exactly Windows' default 15.6 ms timer step: a 1 ms game sleep or our 2 ms wait poll
    really took ~15 ms. Expectation: the loader's loop gets much faster / the reset pattern changes.
  - Correctness (as Xenia): absolute (positive) timeouts were treated as "already expired"; sleeps were capped
    at 1 s. Both now handled properly.
- Test 5 (19:26): timer fix confirmed — 900 frames in 60 s (was 600). Objects still run out.
  The three worker threads stuck in "D3D wait for GPU" (devices 40013600/4000E500/40018680, GPU position 0)
  are a consequence: they got object 00000000 and recorded into nothing.
  Unimplemented calls in the log are network/XAM only (sockets, XUID, system version) — not threading/GPU.
  **Step 3 result:** 3 real kernel bugs fixed (guest locks, data imports, timing), loading stall unchanged.
  Moving to option 2: run the game in Xenia Canary and compare (does it load? what does its log show?).
## Option 2 — Xenia Canary (2026-11-26 19:34)
- In Xenia Canary the game shows the splash screens and **loads to the menus** (crashes later, entering
  character creation — a Xenia problem, not ours). So the game can get past our stall with Xenia's behaviour.
- Xenia's default log has no detail on D3D command buffers; it does confirm a similar thread layout.
- Since the kernel side now matches, back to the GPU (step 2 was unfinished). Compared interrupt delivery:
  Xenia runs the D3D interrupt callback inside a faked DPC (IRQL 2 at PCR+0x18, prcb.dpc_active at PCR+0x150).
  We did not. **Change 5:** do the same. Expectation: if D3D's interrupt handler behaves differently outside a
  DPC (e.g. skips recycling command buffers), the "ran out" error goes away.
  (Xenia's vblank counter is not read anywhere; process type during the callback already matched.)
- Test 6 (19:38, DPC change): no change (900 frames, objects run out at counter 4->5). Kept (matches Xenia).
- **Structure found (static analysis):** sub_82186F08 is the game's top level:
  splash frames -> sub_82185498 (front-end/MENU loop; the only caller of sub_8223CF30) -> after it returns,
  `loop: sub_82186C10()` forever = IN-GAME loop (sub_82186C10 -> sub_821888C0 -> sub_821887D0).
  Only sub_82196600 (hand-out), sub_8223C6D0 (frame callback) and sub_8223CF30 touch the counter 0x8370D788.
  Our main thread is in sub_82186C10, so the menu loop has already returned. The autotest presses A at
  10 s / 14 s and the stall starts at ~17 s — likely the "new game / character creation" step, which is
  exactly where Xenia Canary crashed. Earlier labels "loading loop"/"main game loop" were wrong.
- Next test (logging only, rule 2): `.\test.ps1 -Press none` + log when the menu loop starts/returns.
  Expectation: with no presses the menu loop never returns and objects never run out.
- **Test 7 (19:43, `-Press none`): healthy.** 3300 frames in 60 s (55 fps), 0 errors, 3.2 M GPU packets,
  318 k draws, 3455 swaps; the game plays its attract-mode videos. Objects never run out.
  sub_82185498 returned after ~2.6 s even with no presses, so it is an early intro phase, not the menus
  (label corrected: the in-game loop sub_82186C10 also runs the menus/attract mode).
  **Conclusion:** the "loading stall" only happens after the A presses — i.e. when starting a game, the same
  step where Xenia Canary crashed. Start-up and front-end loading work. Next: find which press triggers it.
- Test 8 (19:46, `-Press "10"`): healthy, 0 errors, 3300 frames; GPU work rose to 12.2 M packets / 1.3 M draws
  (vs 3.2 M / 318 k with no presses), so the press did advance the game (likely into the main menu).
  Next: `-Press "10,14"` (the stall began ~17 s, after the 2nd press, in the old 5-press runs).
- **Test 9 (19:49, `-Press "10,14"`): the 2nd press triggers it.** Right after it the game opens
  sr_city_stream.vpp_xbox2 (starts loading the city = new game) and the objects run out. Same step where
  Xenia crashed, so Xenia is no reference past this point.
  The start-up memset (sub_8263D8D8 via sub_82184260) runs only once, from sub_82186F08, so it is NOT what
  clears the callback after the press. No code writes the slot 0x82839A44 directly (reached via TLS+7720).
  **Logging (rule 2):** CPU hardware watchpoint (DR0, write, 4 bytes) on the slot in every guest thread;
  each write logs ">> frame-callback slot written ..." with value, thread and game call stack.
- **Test 10 (19:54, watchpoint):** the callback slot is written twice, both before any press:
  1. set to 8223C6D0 by 8223CDA8 <- 82184260 <- 82185498 (intro), thread 0;
  2. 3.2 s later set to 0 by memcpy (82702900) in 82186F08: context 0 (0x82839930) copied over context 1
     (0x828399E0) — they are two adjacent 176-byte D3D frame contexts, not a "saved copy". Deliberate, so a
     real Xbox does it too; menus run fine without the callback.
  Hand-out sub_82196600: atomic ++counter; if > 4 return 0 (designed). sub_8263D818 = "frame context for
  this thread" (render thread -> context 1, others -> context 0).
  The callback is only reinstalled via sub_82240558 -> sub_8223CDA8, reached from sub_82232598 / sub_82234628
  (virtual methods only). No reinstall was seen after the press.
  **Logging:** hooks on 82240558 / 82232598 / 82234628 (time, thread, frame context, slot value).
  Question: does the game call them after starting a game (and too late / on the wrong context), or never?
- **Test 11 (19:58, install-path logging):** after the 2nd press the 5 loading workers call sub_82234628 and
  sub_82240558 many times, but the callback slot is never written. sub_8223CDA8 turns out to be a generic
  helper (takes r30+40 / r30+28 and output pointers), not "install callback" — the watchpoint's first stack
  label was a mis-attribution (known issue with host->guest function lookup next to hooks).
  Only **sub_8223CF30** builds the callback address 0x8223C6D0, and it is only called from the intro
  (sub_82185498). So the callback is installed once and cleared 3.2 s later on purpose.
  Yet when city loading starts the counter is at 1, so *something else* resets it. **Logging:** second
  hardware watchpoint (DR1) on the counter 0x8370D788; every write logged with value and game stack.
- **Test 12 (20:02, counter watchpoint) — who resets the counter:** thread 13 (start 82186AF0, created once by
  sub_82186F08) = boot loading-screen thread. It presents every 30 ms (sub_8263DE08 -> callback 8223C6D0 ->
  8223C5E8 writes counter = 1) until flag byte 0x8370DA95 is set (by sub_821FF480), then exits — before the
  first press. After that nothing resets the counter; city loading (2nd press) runs it 1 -> 7 and out.
  Ruled out: sub_82186C10 never returns non-zero (the `li r3,1` lines are arguments to sub_8262FFE0), so the
  top level is not re-run and thread 13 is never re-created.
  **An empty object is not a designed path:** with object 0 the game reads +152/+164/+176 from address 0 and
  calls through it (825D9C94..825D9CC4) with no check. On a real Xbox address 0 is unmapped -> crash. Our
  runtime returns zeros and skips the call (stall); Xenia likely crashes here (its log does not say).
  So on hardware the hand-out must not run dry at this point: the difference is upstream.
  Lead: sub_82196660 (slot reset, called only by the loader thread sub_82188FB8 each pass) resets slots, calls
  sub_8263DC28 / sub_8263DCF0 on the loader's device (+5432) and switches the thread's TLS frame context
  (+7720 = 0x828399E0, +7716, +7696, device +7688). Next: read sub_82188FB8's loop and 8263DC28/8263DCF0 to
  see how the loader expects objects to be recycled per pass.
- **Cause found (static analysis, 20:10): every thread had thread id 0.** The game's "current thread"
  (sub_827166C0) = *(*(PCR+0x100) + 0x14C) = KTHREAD.thread_id. Our KTHREADs were zeroed blocks, so every
  thread had id 0. Consequences:
  - sub_8263D818 ("frame context for this thread": owner thread at 0x83710344 -> its own context, other
    threads -> context 0) saw "current 0 == owner 0" on every thread, so the intro's sub_8223CF30 installed
    the counter-reset callback into context 1 instead of context 0. The later copy context 0 -> context 1
    (sub_82186F08) then wiped it, instead of carrying it over. No reset during city loading -> objects run
    out -> empty object -> null call (real Xbox would crash; Xenia's crash at the same step fits).
  - sub_82637670 (matches the current thread against a table) could not tell threads apart either.
  **Change 6:** KTHREAD+0x14C = thread id and +0x150 = start address (as Xenia), unique ids for our own
  threads (main / GPU interrupt / audio from 0x100); KTHREAD blocks enlarged to a page.
  Expectation: the callback lands in context 0 and survives; "ran out" disappears after the 2nd press.
- **Test 13 (20:11, thread-id fix, `-Press "10,14"`): FIXED.** 0 errors, no "ran out", no null call.
  GPU: 64.7 M packets, 3.6 M draws, 2203 swaps (was ~0 useful work after the press). 2100 frames.
  Loading now goes past sr_city_stream into initial_population_files.vpp_xbox2 (furthest yet).
  At 55 s the main thread waits on an event inside loading code (sub_82250C28 <- sub_821FFAF0), set 291
  times by worker thread 3 — still progressing. Next: longer run to see where loading ends up.
- **Test 14 (20:15, 150 s, `-Press "10,14"`): healthy for the whole run.** 0 errors, 4800 frames (~32 fps),
  197.6 M GPU packets, 10.9 M draws, 4919 swaps. The game keeps streaming sr_city_stream / cmesh_stream /
  initial_population_files (world streaming pattern). Main thread busy in game code (sub_821FFAF0 <-
  sub_822018A0 <- sub_82209A38), not waiting. Probably past loading and running the world/character
  creation, but this cannot be confirmed without real rendering -> step 6 (real graphics) is next.
## Step 6 — real graphics (started 2026-11-26 20:20)
- Our command processor ignored IM_LOAD (0x27) / IM_LOAD_IMMEDIATE (0x2B), so shaders were never seen.
  Added both (as Xenia: type in the low 2 bits of the address / dword 0, size in dwords in the low 16 bits
  of dword 1) and a capture of every unique shader to runtime\build\shaders (local only).
- 6a result (20:22, 90 s): **108 vertex + 69 pixel shaders, 148 pairs** captured (local only).
  Decoder check on 28 of them (tools/xenos/cfcheck.py): all valid. Control flow used: alloc, exec, exece,
  cexecp / cexecpc (predicated) — no loops, calls or jumps, so shaders are straight-line code + predication.
  Plan for 6b: our own microcode -> HLSL translator (format reference: Xenia ucode.h, BSD), compiled on the
  PC at run time with Windows' d3dcompiler_47.dll (no extra install).
- 6b started: runtime/xenos_hlsl.cpp — our own Xenos microcode -> HLSL (SM5) translator. Covers exec/cexec/
  predicated control flow (no loops/calls yet), all 30 vector + 50 scalar ALU ops, exports (position,
  16 interpolators, 4 colours, depth), vertex fetch by "vertex pulling" from a guest-memory buffer
  (endian swap + format decode), texture fetch (1D/2D/3D/cube) per slot. Offline harness
  tools/xenos/translate_test.cpp: 28/28 captured shaders translate. On-PC check: `.\test.ps1 -ShaderCheck`
  (exe --shader-check: translate + D3DCompile every captured shader; failures to runtime\build\shaders_hlsl).
- Shader check run 1 (20:36): crashed at once (0xC0000005 inside a system DLL, likely the shader compiler).
  Now: crash log names the module; the check logs each shader before compiling; D3DCompile runs under
  SEH so a compiler crash counts as a failure for that shader and the check continues.
- Shader check run 2 (20:39): **147 / 189 compile**, 0 translation failures. All 42 failures are vertex
  shaders where the Windows compiler *crashes*. Every failing shader uses a0-relative constant reads
  (`c[(N + a0) & 255]`, skinning); none of the passing ones does (checked on the 13 local vertex shaders).
  Next run retries each failure as B (uint index), C (relative constants from a Buffer<float4>, t40),
  D (optimiser off) and reports which forms compile.
- Shader check run 3 (20:44): of the 42 crashes, **form C (relative constants from a Buffer<float4>) compiles
  all 42**; B and D compile none. Made C the default (relativeConstMode = 2). The renderer must bind the
  float constants twice: as cbuffer b0 and as Buffer<float4> t40 (only used by relative reads).
- Shader check run 4 (20:46): **189 / 189 shaders compile.** Step 6b done. (The "shaders_hlsl" footer line was
  just the summary text; the folder is now cleared each run and the footer only shows when something failed.)
- **6c first version (21:xx): runtime/renderer.cpp.** Direct3D 12, one 1280x720 BGRA8 target + D32 depth, shown
  at each swap (old sprite painting off; `--no-renderer` brings it back). Per draw: translated shaders,
  PSO cache (shaders, topology, blend RB_BLENDCONTROL0, depth RB_DEPTHCONTROL, colour mask), constants from
  registers (VS 0x4000, PS 0x4400, bool/loop 0x4900, fetch 0x4800 with vertex-buffer addresses rebased to
  copies in the upload buffer), viewport from PA_CL_VPORT_* / PA_CL_VTE_CNTL folded into xe_ndc_scale/offset,
  alpha test (RB_COLORCONTROL + RB_ALPHA_REF) in the pixel shader, indices byte-swapped, fans/quads -> lists,
  rectangle lists via a geometry shader, 2D textures decoded (video.cpp) and cached.
  Skipped: resolves (RB_MODECONTROL 6), immediate indices, 3D/cube textures, other render targets, culling.
  The log reports ">> renderer: frame N, draws, drawn, skipped (by reason) ..." every 300 frames.
  Checked here with a Windows syntax check (clang --target=x86_64-w64-mingw32 + MinGW-w64 headers + libc++ 18).
- 6c test 1 (21:00): renderer started (D3D12 OK) but drew 0 of 143,880 draws: every pixel shader failed to
  compile — the alpha-test epilogue used a variable named `pass`, a reserved word in HLSL. Renamed to
  xe_pass. Rule from now on: after any translator change, run `.\test.ps1 -ShaderCheck` before a game run
  (the epilogue was added after the last shader check, so it was never compiled).
  Also seen: 1 draw per frame skipped as a resolve (RB_MODECONTROL copy) — expected for now.
- **6c test 2 (21:04): FIRST REAL FRAMES.** Title screen (logo artwork) and the character-customisation menu
  render; the user saw the city briefly. 99%+ of draws run (only resolves skipped).
  Problems: all text = solid grey/white boxes; at city load 1388 draws skipped "buffer full".
  Texture formats seen: DXT1 78, DXT5 24, CTX1 (60) 12, DXT3 6, k_8 2, 8888 1.
  Cause of the boxes: the DXT decoder made every texel opaque (font glyph shapes live in alpha) and the
  fetch-constant swizzle (dword 3 bits 1-12) was ignored. **Fix:** DXT3 explicit alpha, DXT5 interpolated
  alpha, DXT1 punch-through; swizzle applied after decoding. Textures now upload through their own temporary
  buffers (released when the frame is reused) so city loading cannot fill the per-frame buffer.
  Not yet: CTX1 (normal maps), resolves, 3D/cube textures, culling.
- **6c test 3 (21:09): text renders.** Main menu (New Game / Load Game / ... / Extras) and Player Creation
  (tabs, preset list, prompts) correct. All draws run except resolves; no more "buffer full".
  Missing: the 3D character on Player Creation. Suspects: (1) depth — resolves carry the game's depth clear
  (RB_COPY_CONTROL bit 9, RB_DEPTH_CLEAR 0x231D) which we skipped; with "reversed" depth (clear 0, GREATER)
  our fixed clear to 1.0 makes every 3D draw fail; (2) the character is rendered elsewhere and copied in.
  **Change:** resolves now apply their depth clear (D24 or 20e4 float per RB_DEPTH_INFO bit 16), and the
  frame-start clear uses the last game value. Colour clears still not applied (the last resolve of a frame
  usually clears colour right before the swap). New log line ">> renderer depth:" counts z-tested draws per
  compare function and depth clears.
- 6c test 4 (21:14): still no character. Depth log: z-tested draws are almost all **GEQUAL (49,618)**
  (LEQUAL 78, ALWAYS 1,068) -> the game uses reversed depth; clearing to 1.0 fails every such draw.
  Resolves carried **no** depth clear (0 counted) -> the game's real clear is elsewhere / not decoded yet.
  **Change:** start-of-frame depth clear = 0 when GREATER/GEQUAL draws dominate (until we find the game's own
  clear); log the first 16 distinct resolve settings (">> renderer resolve: ...") to locate the real clear.
- 6c test 5 (21:18): log shows the game **clears depth with a draw** (one ALWAYS/z-write full-screen draw per
  frame), not via resolves (no resolve ever has the depth-clear bit). So depth is not why the character is
  missing. Resolve settings show **render-to-texture**: e.g. RB_SURFACE_INFO 0A020280 (4x MSAA, smaller target)
  resolved with command 1 (copy) to RB_COPY_DEST_BASE 0FB2C000 etc. The menu then draws that texture. We skip
  resolves, so the character texture is never filled, and its 3D draws land under the menu in our single target.
  **Next (6c part 2): render targets + resolves.** Host target per EDRAM surface (RB_COLOR_INFO / RB_DEPTH_INFO
  base + format, RB_SURFACE_INFO pitch/MSAA); resolve = copy the rect into a host texture keyed by the guest
  destination address (RB_COPY_DEST_BASE / _PITCH / _INFO); texture fetches of that address use it; present the
  texture the game swaps to (VdSwap front buffer) instead of the single scene target.
- **6c part 2 (21:30): render targets + resolves.**
  - Colour target per (RB_COLOR_INFO base, RB_SURFACE_INFO pitch), RGBA16F, size = max(pitch, scissor BR x) x
    scissor BR y; depth target per (RB_DEPTH_INFO base, size). Viewport/NDC and scissor use the target size.
  - Resolve (RB_MODECONTROL 6): source = RB_COLOR_INFO/COLOR1-3 by RB_COPY_CONTROL bits 0-2; commands 0/1 copy
    (RB_COPY_DEST_PITCH width/height) into a host image keyed by RB_COPY_DEST_BASE; texture fetches of that
    address use it. Colour clear (bit 8, RB_COLOR_CLEAR ARGB) and depth clear (bit 9) applied to the source.
  - VdSwap passes the front buffer (fetch constant at r4) in the swap packet; the swap blits that resolved image
    to the window (fallback: last drawn target). Log: ">> renderer targets: ..." every 300 frames.
  - Not yet: EDRAM aliasing, write-back to guest memory, depth resolves, MSAA, texture sign/gamma.
- 6c part 2 test 1 (21:25): title screen shown through the new path (900/900 frames from the game's front
  buffer). Crash when city loading creates new targets (960x960, 160x128, 640x384, 800x736): access to 0x28
  inside a D3D12 DLL. Cause: growing a target / re-creating a resolved image released the old resource while
  the open command list still referenced it. **Fix:** replaced resources go to the frame's deferred-release
  list (freed after the GPU finishes that frame). Fail() now also logs the device-removed reason.
- **6c part 2 test 2 (21:29): PLAYER CREATION 3D SCENE RENDERS** (sky, ground, character) behind the menu.
  Problems: right third black + a repeated strip (tiled rendering), character washed out / over-bright.
  Tiling: the game draws the 4xMSAA 1280x720 frame in EDRAM tiles, shifting each with PA_SC_WINDOW_OFFSET
  (applied when PA_SU_SC_MODE_CNTL bit 16 is set); each tile's resolve takes its rectangle from the resolve
  draw's 3 vertices (vertex fetch 0) + window offset, and Direct3D advances RB_COPY_DEST_BASE to the 32x32
  macro tile of the destination point. We ignored the window offset and copied every tile to (0,0) of a
  separate image. **Fix:** window offset in the NDC mapping and the scissor (unless TL bit 31), resolve
  rectangle from the vertices (clamped to the scissor, 8-pixel aligned), and an advanced destination base
  inside an existing resolved texture is turned back into x / y (pitch / 32 macro tiles, bytes per pixel
  from RB_COPY_DEST_INFO format).
- **6c part 2 test 3 (21:33): full Player Creation frame correct** (tiles line up: sky, ground, character,
  menu, prompts). Remaining: skin glows white / washed out while the T-shirt looks right.
  Suspect: CTX1 (format 60) normal maps were not decoded (read as zeros) -> broken lighting on skin.
  **Change:** CTX1 decoding (per 4x4 block, 32-bit endian swap; dword 0 = endpoints x0 = bits 8-15,
  y0 = 0-7, x1 = 24-31, y1 = 16-23; dword 1 = DXT-style 2-bit indices, 4-step blend) -> R = x, G = y.
  If the skin is still wrong next: texture sign (fetch dword 0 sign_x..w bits 2-9: signed formats)
  and gamma are the next suspects.
- 6c part 2 test 4 (21:41): with CTX1 the face shows detail and shading; still pale / slightly see-through,
  whole image hazy. **Changes (standard Xenos behaviour, as Xenia):**
  - texture sign per channel (fetch dword 0 bits 2-9: unsigned / signed / biased *2-1 / gamma -> linear),
    passed per slot in XeSystem.xe_tex_sign and applied after every sample (remapped through the CPU swizzle);
  - gamma render target (RB_COLOR_INFO format 1 = 8_8_8_8_GAMMA): pixel shader converts linear -> gamma;
  - culling: PA_SU_SC_MODE_CNTL bits 0/1 cull front/back, bit 2 face (0 = CCW front); off for rectangle lists.
  Translator changed -> shader check first.
- 6c part 2 test 5 (21:47): black screen (all draws run, front buffer presented). Most likely culling with the
  wrong winding: Xenia's rule (face 0 = CCW front) assumes Xenia's NDC orientation; ours keeps the Xbox's, which
  mirrors winding -> every menu triangle culled. **Change:** face 0 = clockwise front. Added `--no-cull`
  (use with test.ps1 -Extra "--no-cull") to confirm/rule out culling in one run.
- **6c part 2 test 6 (21:55, 120 s run): full Player Creation scene in correct colours** — alley background
  (brick buildings, fire escapes, trees), character with hair, natural skin, menu. Texture sign/gamma + gamma
  targets fixed the haze; flipped winding is right (earlier "black" was the loading screen: Player Creation
  only appears ~frame 880-900, so use -Seconds 120 for screenshots).
  Remaining: face flat / mask-like with a vertical seam. Suspect **memexport** (vertex shaders writing to
  memory, exports 32/33, ignored by the translator) used for face morph targets (game loads morph_stream);
  to confirm: check whether the face draws' vertex shaders contain memexport before implementing.
## 2026-11-27
- Face investigation: none of the 28 locally translated shaders uses memexport. The shader check now reports
  shaders that write export registers 32-37 (memexport) and vertex shaders that sample textures (the other
  common GPU mesh-deformation method), so the full set on the PC (incl. Player Creation's) can be checked.
- Shader check (13:01): **423 shaders** captured now; **0 use memexport, 0 vertex shaders sample textures**
  -> memexport is NOT the face problem. 4 pixel shaders failed with the optimiser on (compile with it off):
  real error X4000 "variable 'r' used without having been completely initialized" (the compiler cannot
  prove the register-zeroing loop covers what dynamic indexing reads). **Fix:** [unroll] on the set-up loops
  (r, interpolators, outputs, colours); renderer retries any failing shader with the optimiser off.
  These 4 are likely new Player Creation shaders (captured yesterday evening) -> their draws were skipped,
  which may be part of the face problem.
- Culling test (13:14, `--no-cull`): face, eyes, teeth and full hair present (character ghostly again).
  So yesterday's flipped winding culled the **fronts** of 3D meshes (we saw the inside of the head). The
  "black screen" that led to flipping it was the loading screen (Player Creation appears ~frame 880-900).
  **Fix:** back to Xenia's rule (face 0 = counter-clockwise front). Expect: opaque character with features;
  the ghostly look should go with back faces culled. Also note the background changed with culling off
  (sky instead of alley) - check which one is right once culling is correct.

## 2026-11-27 - ghostly character: depth is never cleared

- Culling back on Xenia's rule: face, eyes and hair are present; sky background is what the game intends. The character still looks see-through.
- Renderer stats: 3.66M draws use GEQUAL (reversed depth), 13.8k use ALWAYS, and resolve depth clears = 0. Our depth buffers are only cleared once, when created.
- Suspect: the game clears depth with a full-screen ALWAYS draw, which lands on a different depth buffer (we key them by base + width + height), so the scene's depth buffer keeps old values.
- Added `--dump-draws N` to log every draw and resolve in frame N, to confirm before changing anything.

### Frame 1500 draw dump (Player Creation)
- Depth IS cleared each frame, by a full-screen rect drawn with depth func ALWAYS + depth write (depthctl 0x8777), on the same depth base as the scene. The "never cleared" theory is wrong.
- Passes: depth-only pre-pass on surface 0x0A020280 / depth base 0x300 (colour mask 0) -> resolve; then the colour pass on surface 0x0C810320 / depth base 0x398.
- In the colour pass the character pieces (VS F859F799.., 2559737E.., 1897F171..) are drawn opaque (blend 0x00010001), GEQUAL + write.
- They are followed by ~250 alpha-blended draws (blend 0x07060706: src alpha / inv src alpha) using PS A2BA2FBD8FD79FDC and F18339A3307F1D3E (+ C91C1229.., 87262D79.., F1E340DB..).
- Next suspect: those blended draws cover the character because they are not depth-rejected. Added `--skip-shader h1,h2` to hide them and see what they are.
- `--skip-shader A2BA2FBD8FD79FDC,F18339A3307F1D3E`: no change, so those blended draws are not the cause.
- Real cause (likely): STENCIL. Our renderer ignored stencil completely. The game draws the character with stencil enabled
  (RB_DEPTHCONTROL bit 0 set, e.g. 0x00708767 / 0xE0700263), then draws full-screen quads (additive 0x01010101, 0x01060106)
  for fog / glow / sky haze that should be masked off the character by a stencil test. Without stencil they wash over him.
- Fix: depth targets are now D32_FLOAT_S8X24_UINT; PSOs set stencil enable/funcs/ops from RB_DEPTHCONTROL (layout and op
  enum from Xenia registers.h / xenos.h), read/write masks from RB_STENCILREFMASK (0x210D), ref per draw; resolve clears
  also clear stencil (RB_DEPTH_CLEAR low 8 bits).
- RESULT: stencil fixed it. Character is solid, alley background, correct skin and hair. Commit 1b1caec.
- Left: eyebrows draw white, eyes are black, and a thin vertical line runs down the middle of the frame (likely the
  tiled-rendering tile boundary). Our decoder only knows formats 2, 4, 6, 18-20, 60, and 3D/cube textures are not done;
  anything else gets a black stand-in. Added a log line per missing texture kind (shader, slot, format, dimension).
- Missing-texture log: almost every scene shader (character head included) samples slot 15 = format 23 (k_24_8_FLOAT)
  960x960 = the shadow map. It is made by a resolve with source 4 (depth) from surface 0x0F0003C0 (pitch 960), which we
  skipped (we only copied colour). Also missing: cube maps (dimension 3; DXT1 768x128 and 565 128x128) for reflections.
  Slot 14 format 0 fetch type 0 is simply unset by the game.
- Fix 1 (this commit): depth resolves. Depth targets are now R32G8X24_TYPELESS (DSV D32_FLOAT_S8X24_UINT); a source-4
  resolve copies the depth plane to a full-size R32 scratch, then the rectangle into an R32_FLOAT image at the
  destination address. Cube maps next if the eyes are still wrong.
- Depth resolves work (894 per 300 frames; slot 15 no longer missing). Eyes/eyebrows unchanged; user saw some flicker on
  the floor behind the character (possibly shadow sampling). Only cube maps are still missing, and not in the head shaders.
- Added `--highlight-shader h1,...` (pixel shader output painted magenta, green, blue, yellow, cyan, red in order) to find
  which shader draws the eyes and eyebrows.
- Highlight run 2: hair = PS 26A95CE7 (yellow), eyebrows = PS 448FC2F7 (cyan, with some white from another blended
  layer on top), eyes AND shirt = PS 4EA14A41 (magenta; a 6-texture layered character shader), skin = some other shader.
- Noticed while reading 448FC2F7: the shadow code (predicated on p0) samples the shadow map 4 times at the SAME
  coordinate (the fetch instructions' x/y offsets are ignored) and uses fetch opcode 19 (getWeights), which we don't
  translate -> the floor flicker. To fix later.
- Added `--probe-shader HASH:N` (output the Nth texture fetch's raw result) to check whether the eye / eyebrow
  textures themselves come out right.
- Probe run: raw eye texture (4EA14A41 fetch 1) looks like a proper eye -> the texture is fine, the shader maths blacks
  it out. Eyebrow shader's tex0 comes out yellow-green (looks like a mask / normal-type texture, not a colour map).
- Translator: texture fetches now apply their per-instruction texel offsets (word 2 bits 16-20 / 21-25, half texels),
  and fetch opcode 19 (getWeights) returns frac(coord * size + offset - 0.5) like Xenia. The shadow code's 4 taps now
  land on 4 different texels and get real bilinear weights (expected: floor flicker gone, maybe eyes no longer shadowed).
- Right-hand side of the screen: the game draws the screen in 2 tiles (EDRAM too small); a vertical seam and the right
  tile looking washed out mean some pass is only reaching the left tile. To investigate after the face.
- Fetch offsets + getWeights: no visible change (eyes still black, floor still flickers). Shader check: only the same 4
  optimiser-fallback shaders (compile fine without the optimiser), nothing new broken.
- Both the eye shader (4EA14A41) and eyebrow shader (448FC2F7) end with colour = (r1 + r0.yzw or r2) * (1 - fog) + fog * c6.
  Extended `--probe-shader HASH:rN` to show register N just before the colour output, to see which term is wrong.

### 2026-11-27 - ROOT CAUSE of black eyes / white eyebrows (found by comparing our decoder with Xenia's)
- Checked our ALU source/swizzle/negate/abs/relative decoding, scalar operand selection (a = W, b = X or Z, const-temp
  ops 42-47), all vector and scalar opcode numbers, and the exec/cexec field layout against Xenia ucode.h: all match.
- MISMATCH: control-flow opcodes 13/14 (kCondExecPredClean / ...End). Xenia: these are cexec on a BOOL CONSTANT (same
  layout as 3/4). We emitted `if (p0 == cond)`, and since these shaders never set p0, every such block was skipped -
  whole lighting / shadow sections of the character shaders (the "if (p0 == true)" blocks seen in 448FC2F7 / 4EA14A41).
- Fix: 13/14 now use XeBool(boolAddr) like 3/4. Eye shader: 7 bool-conditional blocks, 0 predicate blocks.
- cexec fix: EYES FIXED (lit, iris + white). Eyebrows still white.
- Highlight runs: the white brow streaks stay white whatever shader is painted or hidden (incl. the brow shader itself),
  so they are not one draw's colour. Likely cause: our render targets are all RGBA16F, while the game's targets are
  8_8_8_8 etc. (0..1). Values over 1 (or alpha over 1) that the Xbox would clamp survive and get blown up by the
  glow / composite passes into white.
- Fix: the pixel shader epilogue clamps to the real target's range (RB_COLOR_INFO format, Xenia's enum): 8_8_8_8,
  8_8_8_8_GAMMA, 2_10_10_10(_AS_10_10_10_10) -> 0..1; 2_10_10_10_FLOAT(_AS_16) -> 0..31.875 rgb, 0..1 alpha;
  16_16 / 16_16_16_16 -> -32..32.
- Render-target range clamp: no change to the eyebrows (kept; it is correct anyway).
- Added `--pixel-log FRAME,X,Y`: after every draw of that frame, the screen pixel (window offset applied) is copied from
  the draw's target to a readback buffer; the log lists each draw/resolve that changed it (shaders, blend, depth, value).
- PIXEL LOG (frame 1500, right eyebrow, second tile at (57,307) of surface 0x0C810320) - the real cause:
  - environment draw writes the background; an additive pass (blend ONE/ONE) pushes ALPHA to 2.0;
  - the eyebrow shader writes a correct brown (0.124 0.088 0.045, a 0.412);
  - then the game's multi-pass skin lighting runs 3 times: resolve the target -> draw PS C5F13631 reading that copy ->
    additive PS 78C752EB. Each pass reads back alpha that was allowed to exceed 1 (1.41), and by the third pass the
    result is 1.0 1.0 1.0 (white).
  - On the Xbox these targets are 8_8_8_8: blending saturates at 1, so alpha never exceeds 1. Our RGBA16F targets don't
    saturate blending (the shader-output clamp can't help, it's the blend result).
- Fix: colour targets now use a host format per guest format: 8_8_8_8 / 8_8_8_8_GAMMA -> R8G8B8A8_UNORM, 2_10_10_10 ->
  R10G10B10A2_UNORM, others stay RGBA16F. Targets are keyed by (base, pitch, format); PSOs and resolve copies follow
  the target's format.
- UNORM targets (log shows host format 28 = R8G8B8A8_UNORM for all scene targets): eyebrows still white. Kept (correct).
- Read the skin light-pass shader C5F13631 (the one that wrote 1,1,1): it normalises vectors with rsq() then
  multiplies. Xenos multiplication is the D3D9 legacy kind: 0 * anything (inf, NaN) = +0 (Xenia ucode.h notes this
  causes "white specular on characters" when missed). Our HLSL used IEEE multiply, so a zero vector (rsq(0) = inf)
  gave NaN / inf -> clamped to white.
- Fix: XeMul / XeMul4 / XeDp4 helpers; mul, mad, dp4, dp3, dp2add, dst and the scalar muls (muls, muls_prev,
  muls_prev2, mulsc) use them.
- Legacy multiply: no visible change to the brows (kept; matches Xenia). Checked CTX1 decode against Xenia
  (endpoints and weight order): it matches.
- Next: pixel log + probe of the skin light shader C5F13631 at r1 (the diffuse term, before specular and fog) to see
  which term reaches 1.0.
- Probe C5F13631:r1 (diffuse term of the skin light pass) shows the brows bright red/orange (saturated), the rest of
  the face normal -> the diffuse term is already too strong at the brows. Pixel log did not fire: that run only got to
  ~1000 frames in 120 s (frame rate varies), so use a frame around 960.
- build_exe.ps1: hooks are applied in one pass (each generated file read once) and skipped entirely when hooks.txt is
  unchanged and the generated code is older than the ppc\.hooks_applied stamp; prints one summary line.
- Pixel log at frame 960 (brow pixel): the eyebrow shader writes the correct brown (0.125 0.090 0.047, a 0.412), then
  the per-light skin pass (C5F13631, depth GEQUAL no write, stencil EQUAL) redraws the SKIN at that pixel and
  overwrites the brow; three lights later the pixel is white. On the Xbox the skin redraw must FAIL the depth test
  there, i.e. the brow sits in front of the skin. We never implemented polygon offset (depth bias), which is how
  decals are pushed in front.
- Fix: depth bias from PA_SU_SC_MODE_CNTL bits 11/12/13 + PA_SU_POLY_OFFSET_FRONT/BACK_SCALE/OFFSET (0x2380-0x2383),
  converted as Xenia (offset -> integer bias, float24 in steps of 8; scale / 16 -> slope-scaled bias), part of the PSO.
  Logs the first uses (">> renderer: polygon offset for ps ..."); `--no-depth-bias` turns it off for comparison.
- Polygon offset works (5 shaders use it: shadow/decal ones) but NOT the eyebrow shader 448FC2F7, so it doesn't explain
  the brows. Kept (correct as Xenia).
- New lead: the skin light pass C5F13631 reads tex0 at the brow pixel as plain grey (0.455 0.431 0.412) - i.e. its skin
  texture has no eyebrows in it. In Player Creation the face texture is probably built at runtime (skin + brows painted
  into a render target, then resolved). Added `--log-textures h1,h2` (address / format / size / swizzle / whether it is
  a resolved image, per slot) to see where that texture comes from.
- Pixel log now also records the DEPTH at the pixel after every draw (depth plane -> full-size R32 scratch -> 1 texel to
  readback), so we can see whether the skin light pass should have been rejected by depth at the brow.
- Pixel log with depth + texture log (frame 960, brow pixel) - corrects the earlier reading:
  - C5F13631 is NOT a skin pass: its textures are exactly the eyebrow's (slot 0 11A28000 / 11A3F000 DXT1, slot 1
    01E38000, slot 2 005A2000 CTX1). It is the EYEBROW's per-light pass (VS 16889B5C). Depth at the pixel stays at the
    brow's 0.1217187 throughout, so depth/stencil behave; the texture is not a runtime-built one either.
  - Per light: C5F13631 writes that light's lighting of the brow (light 1: 0,0,0; light 2: 0.337 0.259 0.157;
    light 3: 1,1,1 saturated), then 78C752EB adds the running total (a resolved copy). Light 3 alone saturates.
- So the bug is in what C5F13631 computes for light 3 at the brow (shader maths or that light's constants).
  Probe registers are now divided by 16 so values above 1 survive the 8-bit target, and with --pixel-log +
  --log-textures the pixel shader constants of each of that shader's draws are logged.
- Constants + scaled probe (r1/16) for the eyebrow light pass C5F13631: each light is drawn twice (first with c34 =
  (60,0,0,0), second with c34/c35 = light data); only the second touches the pixel. Light colours (c2) are sane
  (~0.5-0.7). At the probe point r1 = (1.0, 0, 0) for all three lights = fog factor 1 in x, diffuse y/z ~0. So the white
  comes from r0 (diffuse + specular sum); specular uses pow(x, 13) (c31.x = 13), which explodes if x > 1. c27..c32 hold
  scalars in .x with junk in .yzw (game uploads scalars from a float array) - only .x is read, harmless.
- Next: probe r0 (/16).
- Probe r0/16 at the brow (diffuse + specular sum): lights 1 and 2 small; light 3 has r0.x and r0.y >= 16 (still
  saturated after /16), r0.w ~0.4. So one term of light 3's sum is enormous.
- Added `--trace-shader HASH` (with --pixel-log): the translator emits XeTrace(id, register) after every instruction
  for that one pixel shader, writing to a root UAV (u0) only at the pixel-log pixel; after the frame every draw's
  results are logged per instruction ("[k] vector/scalar = ..."), and the shader's HLSL with // [k] markers is saved as
  runtime\build\trace_<hash>.hlsl. One run shows every intermediate value - no more one-register probes.

### 2026-11-27 - ROOT CAUSE of the white eyebrows (shader trace)
- Trace of the eyebrow light pass C5F13631 at the brow pixel: the normal map (slot 2, CTX1 16x16 at 005A2000) samples
  (0, 0) -> normal (-1, -1) -> N = (1, -1, -1) (length 1.73) -> N.H = 1.69 > 1 -> pow(N.H, 13) = 939 -> white. Light 3 is
  simply the light whose half-vector lines up.
- Why (0, 0): the texture has PACKED MIPS (fetch dword 5 bit 11). On the Xbox a level whose shorter side is <= 16
  texels sits inside a shared 32x32 tile, at texel offset 16 along x (y for wide textures) - Xenia GetPackedMipOffset.
  We read it from (0, 0), i.e. empty memory.
- Fix: GetTexture applies that offset (TexInfo.offX/offY; decoder offsets in elements, /4 for block formats).
  Affects every small texture with packed mips (normal maps, masks, detail textures) across the game.
- RESULT: packed-mip fix -> eyebrows correct (brown, shaded). Player Creation face is now complete.

### 2026-11-27 - batch 1 (mips, samplers, seam data)
- Mip levels: textures now upload their whole mip chain, laid out as Xenia's GetGuestTextureLayout (mips from the mip
  address, power-of-two level sizes, 32-block pitch/height alignment, 4 KB per level, packed tail with
  GetPackedMipOffset; a level-0 tail uses level-0 sizes). Expected: no more shimmer / flicker on distant surfaces.
- Samplers: the 32 static linear+wrap samplers are replaced by a sampler table built from each fetch constant (clamp
  x/y/z, mag/min/mip filter, anisotropy, LOD min/max/bias, border colour), enums as Xenia. Tables are cached (64 max).
- Seam: --pixel-log now takes a second pixel (FRAME,X,Y,X2,Y2) so the two tiles can be compared draw by draw.
- Batch 1 run: floor still flickers (so not missing mips). Sampler tables overflowed ("more than 64") because the
  cache lived forever across frames -> now each frame in flight owns half the heap, cleared when reused, with 16-entry
  tables (s0..s15; s16..s31 static defaults) = 64 tables per frame. The pixel log didn't fire: this run reached only
  ~906 frames in 120 s, so use a frame number just after Player Creation appears (~895).
- Two-pixel log either side of the seam (frame 895, x 796 / 804): both tiles produce matching values all the way through
  the final composite (0.529 vs 0.502), so the right half is NOT washed out any more (the UNORM / stencil fixes took
  care of that). Only the 1-px line at x = 800 remains.
- Fix (from Xenia draw_util.cc GetHostViewportInfo): PA_SU_VTX_CNTL.pix_center = 0 (D3D9 integer pixel centres, what
  Xbox games use) -> add 0.5 to the viewport offset. We never did, so everything was half a pixel off; the post passes
  that read both tiles back meet with a half-texel error at the tile edge.
- Sampler tables still overflow (>64 distinct per frame); next: smaller tables keyed only on used slots, or a
  per-draw ring (to do).
- RESULT: half-pixel offset removed the seam. Remaining: on the right tile (screen x >= 800) the alley buildings are
  missing - the brick building on the left ends exactly at the tile boundary. Checked against Xenia: tile predication
  (SET_BIN_MASK/SELECT, predicated packets), EVENT_WRITE_EXT and _ZPD handling all match. Next: --dump-draws now logs
  each draw's window offset, scissor and viewport, to compare the two tiles' draw lists.
- Pixel log, left brick (594,193) vs right sky (1044,193): left gets a distant building (4003005534 / A2BA2FBD, depth
  0.0036) which writes stencil 1, so the sky (stencil EQUAL 0) skips it. Right: no building draw ever changes the pixel,
  so stencil stays 0 and the sky fills it. Both tiles receive the same draws with correct window offsets/scissors.
- Added pixel probes (with --pixel-log; uses the second pixel): for each draw whose scissor contains the pixel, two
  1-pixel occlusion queries - depth/stencil off (does the geometry cover the pixel?) and the real tests without writes
  (does it pass?). Tells "not covering" from "rejected" for the missing building.
- PROBES at the right-tile sky pixel (1044,193): the distant building draws (A18F7D66 / F18339A3, depth GEQUAL) DO cover
  the pixel but are REJECTED by the depth test. Tile 2 starts with depth 0.0062639 at that pixel instead of the cleared
  0. Tile 1 is cleared by a rect (8777, viewport 400+400) and reads 0.0; the clear before tile 2 is a mode-5 rect
  (8777, window 0, viewport 640+640). Suspect: that clear's depth comes out 0.0063 on our side (viewport z mapping or
  clipping of rect-list clears). --dump-draws now logs VTE, z scale/offset, clip control and the vertex data of rects.
- Rect dump: the tile clears use PA_CL_VTE_CNTL 0x300 = no viewport scale/offset, vtx_xy_fmt=1, vtx_z_fmt=1,
  vtx_w0_fmt=0 (screen-space rects whose W is given as 1/W and XY/Z already divided). We ignored VTE bits 8-10.
- FIX (Xenia d3d12_command_processor.cc + dxbc translator epilogue): vertex shader epilogue now does w = 1/w unless
  vtx_w0_fmt, xy *= w if vtx_xy_fmt, z *= w if vtx_z_fmt, before the viewport mapping (flags in xe_flags.z).
  Expected: the clear before the right tile writes the right depth, so the far buildings pass there.
- VTE W0/XY/Z fix: shader check fine (same 4 fallback shaders), but the right tile still lacks the far buildings.
  Kept (matches Xenia). The right-tile depth at the start of tile 2 is still the open question.

### Where we stopped (2026-11-27, end of session)
- Player Creation renders correctly on the left tile: face, eyes, eyebrows, hair, skin, lighting, shadows, haze.
- Open: (1) right tile (screen x >= 800) loses distant buildings - their draws cover the pixel but fail GEQUAL against
  a stale depth (~0.0063) that the inter-tile clear should have reset to 0; next step: pixel-log the TARGET pixel of
  the clear (screen x = 244 in tile-1 coordinates, i.e. --pixel-log 895,244,193) to see what the clear rect writes
  there, then compare with Xenia's handling of rect-list clears / depth-only (mode 5) draws.
  (2) floor flicker (mips ruled out) - pixel-log a floor pixel on two consecutive frames.
  (3) audit list in PLAN.md (cube/3D textures, more formats, two-sided stencil ref).

### 2026-11-27 evening - right tile buildings: ROOT CAUSE
- Pixel log of the shared EDRAM spot (screen 244 in tile 1 = screen 1044 in tile 2): in tile 1 a far building writes
  depth 0.0062678; the clear before tile 2 (ALWAYS + write) leaves 0.0062678 - i.e. the game's clear value IS that
  depth (its "far" value), not 0. In tile 2 the same building, at the same depth, then fails GEQUAL by a hair.
- On the Xbox depth is stored as 20e4 float (RB_DEPTH_INFO bit 16 = 1 here, depth info 0x00010398): both values round
  to the same 20e4 number, so GEQUAL passes. Our D32_FLOAT keeps the tiny difference.
- Fix (Xenia's float24 "rounding" mode): every pixel shader now outputs SV_Depth, rounded to 20e4 and back
  (XeFloat32To20e4 + XeFloat20e4To32, round to nearest even) when the depth target is float24 (xe_flags.w).
  Cost: early depth test is off for all draws (optimise later, e.g. only for float24 targets / conservative depth).
- Float24 rounding: no change on the right tile (kept; matches Xenia). CORRECTION of the reasoning above: the clear
  shader (VS 14432978 reads x, y, z from the vertex stream, w = 1; the vertex data has z = 0) clears depth to 0, not to
  0.0062678. So the log really says the inter-tile clear did NOT change that spot's depth at all - the clear is not
  reaching that depth buffer/pixel on our side. Both the VTE fix and the rounding fix were theories the data did not
  confirm (rule 4 broken). Open question for next session: why a depth-only (mode 5) clear rect at window 0 does not
  write the depth target - check which depth resource and size it binds (GetDepthTarget key) and whether the rect
  survives clipping, by comparing the clear's own target/scissor/viewport with the scene draws'.
- Probes at the shared EDRAM spot (244,193): the clear between the tiles (DB8EA0EB rect, depth ALWAYS + write) changes
  the COLOUR there but leaves the DEPTH at the left tile's 0.0062642; then the right tile's far buildings
  (4003005534 / A2BA2FBD) and the sky are rejected by depth there. Root cause of the missing depth write still unknown
  (same depth buffer, same size; the start-of-frame clear with the same shader does write 0).
- Workaround (one fix run, as the rules say): after a rectangle draw with the game's clear shader (VS 14432978) and
  depth ALWAYS + write, also ClearDepthStencilView over its scissor to the rectangle's z (read from its vertices,
  mapped through the viewport z). Logs ">> renderer: rectangle depth clear". Replace with the real fix once found.
- RESULT (2026-11-27): both tiles now render; the right tile shows the alley buildings and sky. Player Creation's
  whole screen draws. Next on Player Creation: floor flicker (right side, behind the character).
- Added `--pixel-frames N` (with --pixel-log): log the pixel's colour/depth history for N consecutive frames in one
  run (probes and trace still only for the first frame), so a flicker shows up as a frame-to-frame difference.
- Floor flicker: GONE after the depth-clear workaround (user saw none). Pixel log frames 960-963 at (1207,467) and
  (1107,507): identical final colour every frame (0.275 0.267 0.255 / 0.145 0.145 0.149). The flicker was most likely
  the right tile's floor fighting the left tile's leftover depth. Player Creation: no known rendering issue left.

### 2026-11-27 night - Begin Game: stuck on the cutscene loading screen
- After Begin Game the game loads cs_tss_intro.vpp (in-engine intro cutscene), misc2, morph_stream, then nothing more
  is opened; the main loop keeps running (normal frame sleep) and frames keep presenting the loading screen. No errors.
- Theory to CHECK (not fix yet): the cutscene waits on audio. XMA contexts are zeroed blocks and the XMA decoder
  registers (0x7FEA0000) are plain memory - nothing consumes input or produces output, so audio-synced playback never
  advances. Diagnostic: the watchdog dumps the XMA contexts and non-zero XMA registers every 20 s.
- Input: keyboard and mouse added (keybinds.ini). test.ps1 defaults now 90 s, A at 10 and 14 s; --press takes a
  button letter ("45Y").
- Run 2026-11-27 21:13 (120 s, presses 10,14,45Y,50): start-up loading was slow this time (frame 900 only at ~83 s),
  so the 45 s / 50 s presses fell while the game was not reading the pad and were lost. The user pressed Y at ~105 s;
  the 120 s limit then ended the run during the post-Begin-Game load (the "black screen then closed"). The XMA dumps
  are all from before the cutscene, so the audio theory is still unchecked. Fix to the test tool: an auto press now
  starts at the first pad read at or after its time, so presses are no longer lost during loading.
- Run 2026-11-27 21:20 (240 s, user pressed Begin Game): the intro cutscene LOADS and renders (character close-up,
  street, telegraph pole). So it was never an audio hang - just very slow. Watchdog GPU progress shows long stretches
  where the GPU fence does not move (e.g. 20-35 s, 45-65 s, 105-155 s); start-up is also slow (A press at 14 s was only
  read at ~65 s). Runs before the XMA-dump commit were fast (3900 frames / 160 s); both runs with it were slow.
  Fix run: XMA dump removed from the watchdog (its question is answered). If speed returns, the dump was the cause.
- Cutscene look: hair and eyebrow edges are hard and jagged (alpha test). The 360 likely uses alpha-to-coverage for
  these; check RB_COLORCONTROL alpha-to-mask later.
- Run 2026-11-27 21:26 (XMA dump removed): still slow, same GPU stalls (20-80 s, 125-185 s). CORRECTION: the dump was
  NOT the cause. The stalls line up with "new vertex/pixel shader" lines: every new shader is compiled with FXC on the
  GPU thread, and the game waits on the GPU meanwhile.
- Fix: compiled shaders are cached on disk (runtime\build\shadercache\<HLSL hash>.dxbc), so each is compiled once ever.
  Also logged: any shader compile or pipeline creation over 250 ms, and every 300 frames the total compile / pipeline
  time ("renderer time:"). The first run after this fills the cache; the second run shows the gain.
- Run 2026-11-27 21:39 (second run with the shader cache): FAST - 13800 frames in 240 s, GPU fence moving steadily,
  only 2 shaders compiled (1.2 s), 146 from the cache. The shader cache fixed the slowness.
- But now the intro cutscene does NOT load: after Begin Game, cs_tss_intro / misc2 / morph_stream are read, then no
  more file activity; the loading screen keeps rendering at full speed for 3+ minutes; all workers idle in waits.
  The same happened in the fast 21:08 run, while the slow 21:20 run DID reach the cutscene -> looks timing-related.
- Diagnostic 1 of 2: the watchdog now lists, every 20 s, which Xbox calls each thread made (top 6), to see what the
  main loop polls while stuck on the loading screen.
- Run 2026-11-27 21:45 (per-thread call counts): while stuck, thread 16 (start 820FA530) appears ONLY after Begin Game
  and polls XMsgInProcessCall ~30 times a second (app 0xFA = the music player, XMP; message 00070009 = XMPGetStatus),
  with the main loop sleep-polling. XMsgInProcessCall was a stub that returned success without writing the status,
  so the game never sees the player's state and waits forever. (Why the slow run got through is not explained yet.)
- Fix (run 2 of the rule = fix): XMsgInProcessCall implemented for the music player as Xenia's xmp_app: always idle,
  GetStatus / GetVolume / GetPlaybackController write their outputs. Each new (app, message) pair is logged once.
- Run 2026-11-27 21:51 (XMP fix): the intro cutscene PLAYS. CONFIRMED: the hang was the music-player status stub.
  Slow because the cutscene's 164 new shaders were compiled for the first time (105 s total, up to 1.4 s each) - the
  cache covers them from now on. Flicker: "buffer full" skipped 155,720 draws - the cutscene needed more than the
  96 MB per-frame upload buffer (vertex buffers are copied per frame), so whole groups of draws vanished at random.
- Fix: upload buffer 256 MB per frame; a vertex range inside a buffer already copied this frame (meshes sharing one
  vertex pool) reuses that copy. "renderer time:" now also prints the most upload space one frame used.
- Also seen: "more than 64 different sampler tables in one frame" in the cutscene (sampler heap limit) - open.
- Run 2026-11-27 21:59 (256 MB upload): no more "buffer full" skips (peak 55 MB/frame). Choppiness = the remaining
  first-time shader compiles (23, up to 1.4 s each; now cached). Flicker remains: the user says it is the pale skin
  showing over the blue sleeves (screenshot: arms of the gang members). Cause unknown - not guessing.
- New tool: F9 in the game window pixel-logs the pixel under the mouse for the next 6 frames (every draw's colour /
  depth there, plus probes on the first). Lets the user point at a flickering spot during a cutscene.
- Run 2026-11-27 22:07: cutscene did NOT load again (it loaded once at 21:51 and 21:59). Same picture: thread 16 polls
  XMsgInProcessCall ~30/s, main loop sleep-polls. Only three (app, message) pairs were ever seen: FA/00070009
  (XMPGetStatus), FC/00058004, FC/00058037 - so the XMP fix was right but not the whole story; still intermittent.
- Diagnostic: every 300th XMsgInProcessCall logs app, message, buffer contents and caller address.
- Run 2026-11-27 22:12 - ROOT CAUSE of the intermittent cutscene hang (the XMP status poll was a red herring: it runs
  all game long, from boot). In hanging runs the audio callback ran only once ever ("callback called 1 times", never
  1000), and thread 900 (our audio thread) sits in the game's callback waiting on event 832AD65C forever.
  The audio worker thread (start 8260CAD8, thread 15) exits ~0.3 s after starting, without unregistering.
  Its loop (read from the recompiled code): wait on event 832AD680 (set by the callback); if state+300 (the driver
  handle) is 0, set 832AD65C and EXIT. The game creates + resumes the worker and only then calls
  XAudioRegisterRenderDriverClient (which writes the handle). 832AD680 can be left signalled from the previous audio
  session, so if the host runs the new worker first it wakes at once, sees handle 0 and quits; the callback then waits
  for a worker that no longer exists. On the Xbox the creator keeps running first, so the handle is always there.
- Fix: new guest threads wait 2 ms before running (the Xbox's "creator runs on first" order).
- Run 2026-11-27 22:21 (2 ms start delay): still hung. The driver WAS registered before the worker started this time,
  and the worker still quit at once - so the "handle not written yet" reading was WRONG. Reading the code properly:
  state+300 is not the driver handle; the audio callback (sub_8260D180) stores the current thread there while it
  runs and clears it after. The worker quits when it wakes on 832AD680 while no callback is running. So the new
  worker was woken by a STALE 832AD680 signal left over from the first audio session.
- Fix: XAudioRegisterRenderDriverClient clears event 832AD680 (logs whether it was set). Also logged: every set of
  832AD680 from outside the audio callback (thread + caller), so if it still happens we see who sets it.
  The 2 ms thread start delay stays (it matches the Xbox order and is harmless).
- Run 2026-11-27 22:26 (clear 832AD680 at register): cutscene PLAYED, audio callbacks kept running (1000+). But the
  event was already clear at the second register ("was 0"), so this run does not prove the fix - it may be luck
  again. Keep watching: a hang shows as "callback called 1 times" and never 1000.
  (Note: the "set outside the callback" log is useless - the audio thread's id reads as 0 there, like the main thread.)
- FLICKER (pale skin on sleeves), F9 pixel log at (269,373), frames 2026 vs 2027:
  skin draw (ps 411B9A2A) writes 0.373 0.275 0.255; resolve to 10832000; then the CLOTHING draw ps 73D0D14BF0A5714F
  (blend 00010001 replace, depthctl 1C700263) writes BLACK (0 0 0 1) in frame 2026 but BLUE (0.224 0.251 0.396) in
  2027; then pass vs 7FA88DE1 / ps 78C752EB adds (blend ONE+ONE) the skin colour on top -> final skin (2026) or
  pale lilac (2027). The vertex shader of the clothing draw differs per frame (996A1B92 in 2026, 9B43C2D5 in 2027),
  same pixel shader. Next: trace ps 73D0D14B at a flickering pixel to see why it outputs black in some frames.
- Run 2026-11-27 22:33 (trace + constants of ps 73D0D14B): traces only landed on frames where the sleeve was blue.
  Pixel log at (349,418): frame 1918 one clothing draw -> blue; frames 1919-1921 the clothing is drawn TWICE and
  both write black. Also: even the "good" frames end pale (blue + the skin colour added by the ONE+ONE pass), so the
  added pass is suspect too. The constants c24-c39 of this shader often hold values that look like integers or
  junk read as floats (1.4e-45, 9.2e-41, nan, (0 0 2 2)) - consistent with the GPU thread reading constant memory
  (LOAD_ALU_CONSTANT) after the CPU has already rewritten it for a later frame.
- Experiment: --gpu-sync makes each VdSwap wait until the GPU thread has processed everything submitted. If the
  flicker / junk constants disappear with it, the cause is the GPU thread running too far behind the CPU.
- Run 2026-11-27 22:39 (--gpu-sync): cutscene HUNG again, with 832AD680 clear at register -> the stale-WAKE theory
  was wrong too. The worker still quit at once. Correct reading of the handshake: callback sets state+300 = busy,
  sets 832AD680 (wake), waits on 832AD65C (reply), then clears state+300. The worker, on quitting, sets the REPLY
  832AD65C once more - and with callbacks stopped nothing consumes it. Next session: the first callback returns at
  once on that stale reply and clears "busy" just as the new worker wakes -> worker sees not-busy -> quits.
  Fix: clear BOTH 832AD65C and 832AD680 at register (logged). Removed the noisy per-set log of 832AD680.
  --gpu-sync result on the flicker: unknown (the cutscene never loaded).
- Run 2026-11-27 22:45 (handshake fix + --gpu-sync): CONFIRMED audio fix - at the second register the reply event
  832AD65C WAS set (1); cleared, the worker stayed alive, callbacks reached 1000+, the cutscene loaded.
- --gpu-sync made the sleeve flicker WORSE. So the GPU thread being behind is not the cause; the opposite fits:
  with the GPU closer to the CPU it more often reads constants the game has not written yet (junk c24-c39).
- Experiment 2: --gpu-lag - the GPU thread only starts a frame's commands after the game has called VdSwap for that
  frame (30 ms escape so a mid-frame GPU wait cannot deadlock). If the flicker goes, make it the default.
- Run 2026-11-27 22:50 (--gpu-lag): flicker WORSE again, plus stutters. Both timing experiments (GPU closer, GPU
  further behind) made it worse -> it is not a CPU/GPU timing race in either direction. The "junk" constants
  c24/c25/c37-c39 are NOT used by ps 73D0D14B (it reads c0 c2 c4 c10 c26-c36 c255), so they are irrelevant.
  Remaining leads: its textures (t0-t2; Saints Row builds character clothing textures at run time by rendering +
  resolving, so a resolved image could be missing/stale in some frames) and the second (black) draw of the same
  mesh. PARKED by the 2-runs rule: --gpu-sync / --gpu-lag stay as opt-in flags, default behaviour unchanged.

### 2026-11-27 night - first look at gameplay
- Run 22:54 (skip cutscene): the city appears for ~3 s with flickering text, then black. Log: from frame ~1800 the
  renderer skips about 900 draws EVERY frame as "descriptors" (1,209,994 such skips by frame 3000). The city draws
  ~5650 draws a frame and each draw takes a 42-descriptor table; the per-frame budget was 200000 (~4760 draws), so
  everything after draw ~4760 in a frame - the final composite / UI passes included - was skipped -> black screen.
- Fix: 450000 descriptors per frame (~10700 draws; 2 frames stay under the 1M shader-visible heap limit). The
  "renderer time:" line now prints the most descriptors one frame used.
- Also seen once: "game called an invalid function pointer 0x8241CD70 (return address 0x8241C040) - skipped".
- Run 2026-11-27 23:01 (450000 descriptors): MILESTONE - in the game world. The user walked around, stole and drove a
  car, and started the first mission. 300 s, no crash, 8400 frames. Busiest frame: 333,565 of 450,000 descriptors,
  89 of 256 MB upload. Still logged: sampler-table limit (64/frame), one invalid function pointer 0x8241CD70
  (from 0x8241C040, skipped). Visible: hard/jagged alpha-tested hair edges (spiky hair in the mission cutscene).

### 2026-11-27 night - sound, step 1
- XAudioSubmitRenderDriverFrame (r3 driver, r4 samples) now plays the frame through XAudio2: 256 samples x 6
  channels big-endian float, channel after channel (layout as Xenia's sequential_6_BE conversion - to be confirmed
  by ear), mixed to stereo, at most ~128 ms queued (older frames dropped). Logs the first non-silent frame.
  XMA (the compressed music / voice / most effects) is still not decoded: expect only uncompressed sounds for now.
- Run 2026-11-27 23:09 (sound step 1): XAudio2 started fine, 20000+ frames played, but "first non-silent frame"
  never logged: every frame the game mixed is pure silence. So the game's sound all goes through XMA (hardware
  decoder) and nothing reaches its mixer until we decode XMA. Frame layout confirmed against Xenia's
  sequential_6_BE_to_interleaved_6_LE (channel blocks of 256 big-endian floats).
- XMA notes (Xenia apu/, BSD): decoder registers are MMIO at 0x7FEA0000 (register index * 4): ContextArrayAddress
  0x600, Context0..9 Kick from 0x650 (each a 32-context bitmask), Clear group after it. Writes here land in plain
  memory for us, so kicks are never seen. Xenia decodes with its own FFmpeg fork (AV_CODEC_ID_XMAFRAMES, not in
  stock FFmpeg); stock FFmpeg has an XMA2 decoder that takes whole 2 KB packets (what older Xenia used).
- Sound step 2 (XMA): runtime/xma.cpp. Contexts now come from one 320-entry array whose physical address is in
  XMA register 0x600 (before, each was allocated alone, so the game's context numbers - computed from the array -
  were garbage and its kick writes landed at odd registers). A thread polls the kick / lock / clear registers every
  1 ms; a kicked context is decoded with FFmpeg's XMA2 decoder one 2 KB packet at a time into its output ring
  (512-sample frames of 16-bit big-endian PCM), input buffers are marked used up as packets run out, and "output
  valid" is dropped when the ring is full. One-shot sounds flush the decoder's delay at the end; streaming contexts
  (1 packet per buffer) never flush. Loops (loop_start / loop_end / loop_count) are NOT handled yet.
  build_exe.ps1 downloads FFmpeg n7.1 (BtbN LGPL shared build) into deps\ffmpeg on first build.
- Run 2026-11-27 23:23: FFmpeg downloaded (n9.0, via the GitHub API) and the decoder started ("XMA: decoder ready",
  contexts at B63D1000), but no context was EVER kicked - the kick registers (0x650-0x659) never went non-zero.
  So the game signals the chip some other way (earlier dumps showed 0x01000000 at 0x69C, 0x6C4, 0x6DC...).
  Diagnostic 1: every 10 s, log all non-zero XMA registers and the first 8 contexts in use.
  ("1 warning generated" in the build = a harmless strcpy deprecation warning.)
- Run 2026-11-27 23:27 (XMA register dump): the game writes its kick / lock / clear masks to registers 0xDF2 / 0xE32 /
  0xE42 - exactly Xenia's 0x650 / 0x690 / 0x6A0 plus 0x7A2. 0x7A2 * 32 = 62528 = 0x3D1000 / 64: the game computes a
  context's number as (physical address / 64) & 0xFFFF without subtracting the array base (0x163D1000). So the
  hardware's array sits on a 4 MB boundary. Fix: allocate the context array 4 MB-aligned. Contexts are filled in
  sensibly (input/output pointers, valid bits, stereo/rate bits), so decoding should follow once kicks arrive.
- Run 2026-11-27 23:33 (4 MB-aligned array): FIRST GAME SOUND - ambient sirens, birds, punch effects. 92 contexts
  kicked, 12 produced sound, no FFmpeg errors. The context dumps show many sounds set up with loop_count 255
  (loop forever, loop start/end in bits) - ambience and music - which we ignored, so they stop after one pass.
- Next: loops (packet-accurate: after the packet holding loop_end, jump back to the packet holding loop_start,
  count 255 = forever). Dump now lists kicked-but-silent contexts with: kicks, "no output buffer" passes, packets fed.
- Run 2026-11-27 23:39 (loops): sound messy and choppy; no menu music, no cutscene voices. "loops" never logged.
  Cause found in our model: a kick only got ONE decode pass (context then switched off, as Xenia's "old" decoder).
  The hardware keeps a kicked context decoding until the game locks it, topping up the output ring as the game
  consumes it - streaming music/voices depend on that, and one pass per kick leaves gaps (choppy) or starves them.
- Fix: kicked contexts stay enabled and are worked every 1 ms until a Lock write (as Xenia's "new" decoder).
- Run 2026-11-27 23:45 (contexts stay enabled): still choppy; no menu music, no cutscene voices; some ambience.
  210 context kicks, 38 "first sound" events - ALL of them mono 24 kHz; NO stereo context has ever produced sound.
  One loop seen working (context 13, packets 0..7, forever). Strong lead for next session: context 0 =
  stereo, 208 packets, loop forever (very likely the menu music): kicked 20 times, "no output buffer" 3 times, but
  packets fed 0 and frames out 0 - Work() never reached the packet feed for it. Check, in order: OpenDecoder for
  2 channels (avcodec_open2 result / FFmpeg XMA2 stereo setup with the 34-byte extradata - log it unconditionally),
  the output-space test for stereo (frame = 2048 bytes), and the input-buffer / current_buffer bits for this context.
  Choppiness of the mono sounds: next check the output ring accounting against the game's read offset.

### 2026-11-30 - sound, plan v2 run 1
- Reading (no runs): the game's XMA register writes are recompiled as PPC_MM_STORE_U32 (sub_8260F0C8 / 8260F2F0 /
  8260F5B0), a macro we may define. Xenia completes a kick before the writing instruction returns and does one
  decode pass per kick; our 1 ms polling let the game read stale context data, and "stay enabled" was not Xenia.
- Change: ppc_overrides.h routes PPC_MM_STORE_U32 to GuestMmioStore32 (plain store + XMA register handling at once);
  one pass per kick; polling kept only as a fallback. Per context: passes and why each stopped (no output buffer /
  decoder failed / ring full / no input), packets fed, frames out; decoder-open failures logged with the error.
- Expected: "register writes are now seen directly" in the log; sound at least as before; the 10 s dumps show where
  the stereo contexts stop. (Changing ppc_overrides.h rebuilds all the recompiled code once: long build.)
- Run 2026-11-30 10:17: game did not start (GPU no activity, 1 frame). My GuestMmioStore32 stored the value raw,
  but PPC_STORE_U32 byte-swaps - so every GPU MMIO write (ring write pointer etc.) went in backwards. Fixed: store
  bswap(value), and the register value the XMA code sees is `value` (what a guest load reads back).
- Run 2026-11-30 10:22 (direct register writes): more sound - more in the intro cutscene, a moment of voice lines in
  the second cutscene; 3 stereo contexts played (first time ever). Log showed: many contexts kicked hundreds of
  times with 0 passes, and stereo context 19 stuck "ring full" (98 of 98 passes) with its 30-block ring.
- Two causes, both confirmed by reading:
  1. The game's kick code (sub_8260F2F0) builds the mask as 1 << (context & 31) and writes it with stwbrx
     (byte-reversed). We read the bits without undoing that, so most kicks went to the WRONG context number; the
     sounds that played did so partly by coincidence. Fix: byte-swap the value before reading the bits.
  2. We wrote output in 512-sample frames (2048 bytes stereo = 8 blocks). A 30-block ring never fills exactly, so
     the write offset never met the read offset, "output valid" never dropped, and the game never took the audio.
     The hardware/Xenia work in 128-sample subframes (one 256-byte block per channel). Fix: write in subframes.
- Run 2026-11-30 10:35: SOUND WORKS - menu music, cutscene voice lines, ambience and the car radio all play
  correctly (user: "perfect"). Sound took 3 of the 5 budgeted runs under plan v2.

### 2026-11-30 - hair / eyebrow edges (budget 3 runs)
- Reading: the game renders the frame with 4x MSAA (FINDINGS: 4x MSAA 1280x720 in EDRAM tiles). With
  RB_COLORCONTROL alpha_to_mask_enable (bit 4) the Xbox turns alpha into a 4-sample coverage mask (Xenia: sample
  thresholds 0.75 / 0.25 / 0.5 / 1.0 minus offset/16, offset from colorcontrol bits 24-31 by pixel x&1, y&1) and
  the resolve averages the samples -> soft edges. We render 1 sample and ignored alpha-to-mask: hard edges.
- Run 1 change: the pixel shader turns alpha into that coverage fraction (0 -> discard, else n/4 written as alpha)
  and an opaque alpha-to-mask draw blends SRC_ALPHA / INV_SRC_ALPHA (= what averaging 4 samples gives). Logs each
  pixel shader drawn with alpha-to-mask (first 24). Expected: softer hair / eyebrow edges; if no alpha-to-mask lines
  appear, hair uses a plain alpha test and run 2 needs a different approach.
- Run 2026-11-30 10:55: hair and eyebrows clearly smoother (Player Creation and the spiky-haired character in the
  first mission). Log: 24 pixel shaders draw with alpha-to-mask, colorcontrol 8700001C / 8700001E (alpha test ON as
  well - GREATER / GREATER-EQUAL - plus alpha-to-mask, offsets 0x87 = 2,1,0,2 per 2x2 pixel); 22 opaque -> now
  blended by coverage, 2 keep the game's own blend. Fixed in 1 of the 3 budgeted runs. The alpha test still trims
  the faintest edge pixels first; the Xbox does the same, so the result should now match it.

### 2026-11-30 - capacity: descriptors + sampler tables (budget 3 runs); gun store crash
- User: entering the gun store marker after the first mission -> black screen, then the game crashes. No log of it
  yet (the log on the PC is from the 10:55 run), so its cause is NOT known - not assuming it is capacity.
- Run 1 change (capacity, from reading our own renderer): each draw took 42 descriptors (t0, t1..t32, t40, t41).
  Now a draw takes 3 (t0, t40, t41) and its 32 textures go in a separate table shared by every draw in the frame
  with the same textures (texGen bumps whenever a texture view is recreated, so a shared table never points at a
  replaced texture). Sampler tables: 128 slots shared by all frames, reused by any draw with the same states, a slot
  rewritten only when no frame in flight uses it (was 64 per frame, overflow logged in cutscenes / city).
- Expected: "most descriptors" far below the old ~334k in the city; no "more than ... sampler tables" message; and a
  log of the gun store crash (exception line + last calls) to read.
- Run 2026-11-30 11:15 (capacity run 1): gun store entered with no crash, first mission completed. Busiest frame
  137,786 of 450,000 descriptors (was ~334k), no sampler-table warning. Capacity DONE in 1 of 3 runs. (The gun store
  crash was never captured; it did not recur.)
- Freezes in that run: 122 first-time shader compiles = 62.5 s (95 over 250 ms each), pipeline creation 19.5 s
  (pipelines were never cached between runs). ~25 fps average (12,900 frames / 513 s).

### 2026-11-30 - freezes (budget 2 runs)
- Run 1 change: pipeline cache on disk (psocache\<key>.bin via GetCachedBlob / CachedPSO; rebuilt if the driver
  rejects it); new shaders compile on 1-4 background threads, draws using them are skipped until ready (brief
  pop-in the first time something new appears). --sync-shaders restores freeze-instead-of-pop-in.
- Expected: run 1 fills the pipeline cache (first-visit pipeline builds still stall); shader compiles no longer
  freeze. A second run through the same places should show most pipelines "from the pipeline cache".
- Run 2026-11-30 11:31 (freeze run 1): user: noticeably smoother, no pop-in noticed, some micro-stutters; clean exit
  (window closed by user at 257 s). Log: 7 shaders compiled in the background, 471 from the shader cache; only 199
  draws skipped while compiling; pipelines 1.3 s in total (0 cache hits - first run with the pipeline cache, which is
  now filled; the driver's own cache already made rebuilds cheap). 7500 frames / 257 s = ~29 fps - close to the 30 fps
  the console version runs at. Freezes DONE in 1 of 2 runs.

### 2026-11-30 - controls + key bindings window (budget 3 runs)
- Reading: Saints Row's 360 controls (StrategyWiki) give pad buttons different jobs on foot and in vehicles (A reload
  / accelerate, X jump / reverse, Y enter / exit, LB kick / look left, RB sprint / look right, LT melee / handbrake,
  RT fire / attack, stick clicks horn / nitrous, D-pad left/right songs / stations).
- Run 1 change: two layouts ([OnFoot] / [Driving] in keybinds.ini, Version = 2; an older file is rewritten with the
  new defaults, mouse settings kept). Switching on the press of the enter/exit key (pad Y) or Caps Lock; the window
  title shows the active layout. F1 opens a key bindings window (own thread): layout choice, action list, Set key /
  Add another key / Clear / Defaults, mouse sensitivity - / +, invert Y, Save (also saves on close); changes apply at
  once. Mouse look: smoothing 40 ms -> 15 ms, smaller minimum movement.
- Known limit: pressing the enter/exit key where it does not enter or exit (menus, "Begin game" in Player Creation)
  also flips the layout; Caps Lock flips it back.
- Run 2026-11-30 11:55 (controls run 1): key layouts feel good; mouse sensitivity "feels off" (stick emulation);
  switching layouts by hand mid-mission is too much. Asked for: raw mouse camera, and automatic on-foot / driving.
- Next, vehicle detection (budget 3 runs): F10 memory search (memscan.cpp). Snapshots alternate on foot / in a
  vehicle; candidates = 32-bit words different between the states and equal to their earlier value in the same state.
  Best case: a word at a fixed address in the game's data section (0x82000000-0x84000000), 0 on foot, non-zero in a
  vehicle - then input.cpp just reads it. If only heap addresses survive, a pointer path is needed (more runs).
- Raw mouse camera: later, its own budget (estimate 4 runs): the game turns the camera by stick x rate; feeding
  mouse deltas straight into the camera angles needs the camera's yaw / pitch found the same way (or via its code).
- Run 2026-11-30 12:02 (F10 search, 8 snapshots): 2.2M candidates -> 124. Fixed addresses in the game's data section
  that are exactly 0 on foot and 1 in a vehicle across all 8: 0x82911A84 and 0x8372CDBC (also 83B92A24; and
  838BFF90.. / 83B92A1C are 1 on foot, 0 in a vehicle). Run 2 change: input.cpp follows 0x82911A84 every poll
  (AutoDetect = 1, default); values other than 0/1 leave the layout alone; logs once if 0x8372CDBC disagrees.
- Run 2026-11-30 12:11 (auto layout): switching on foot / driving works by itself. New: while driving, looking around
  with the mouse also steers the car. Checked (no run): our pad write puts the mouse only on the right stick (bytes
  12-15), and the game's documented controls say the right stick only moves the camera in a car - cause not proven.
- Run 3 change (fix + check): while driving, the mouse looks around only while the right mouse button is held
  (right click is free in the driving layout; F1 checkbox / DrivingMouseLookHold = 0 turns it off). Logged once a
  second while driving with the right stick moved: both sticks as sent - shows whether steering input came from us.
- Run 2026-11-30 12:18: car still drifts while looking (right button held). Log, 11 samples while driving: LEFT stick
  always 0,0 - right stick often at full deflection (+-32767). CONFIRMED: the steering comes from the game reacting
  to the right stick (camera), not from our left stick. Our mouse emulation pushes the stick to full far more than a
  thumb does. Proper fix = the raw mouse camera (move the camera angles directly, no stick). Vehicle detection DONE
  (3 of 3 runs; the hold-right-button option stays as a stopgap).

### 2026-11-30 - raw mouse camera (estimate 4 runs)
- Run 1 (diagnostic): camera angle search in memscan.cpp. F11 = left/right, F8 = up/down: press, turn the camera a
  little the same way, press again... Candidates: 32-bit floats within +-400 that move the same direction on every
  press (radians or degrees, allowing the wrap at a full turn). Fixed (data section) addresses listed first, with each
  candidate's values per press. Expected: a small set holding the yaw and pitch (plus things that follow them).
- Run 2026-11-30 12:28 (camera search 1): left/right 938k -> 833 candidates after 9 presses, but no clean yaw among
  the 60 printed (fixed addresses sorted first, so heap candidates were never shown); the best fixed ones step ~1
  degree per press, far less than the 45-90 degrees turned. Up/down (4 presses): camera matrices (sin/cos rows at
  827D96D8.., 827D9748.., 827D97C8.., 827DDBC0..) follow pitch - derived each frame, not the source. In the camera
  controller area (0x827D9890 = the pointer that changes on foot / vehicle): 0x827D98D8 -0.942 -> -0.327 (pitch in
  radians?) and 0x827D9928 0.000 -> 0.981.
- Run 2 (diagnostic 2 of 2): every F11/F8 press dumps 0x827D9880..0x827D9A00 as floats; ALL candidates go to
  camera_candidates_leftright.txt / _updown.txt; F7 / F6 write +-0.1 to 0x827D98D8 and read it back after 100 ms and
  1 s (does the camera tilt, does the game keep the value?).
- Run 2026-11-30 12:37 (camera search 2): yaw found - 0x83B92CC8, radians -pi..pi, +0.70/+0.71/+1.07/+0.87/+1.04 per
  right turn (wraps 2.11 -> -3.10); 0x8370E438 is its mirror (= -yaw - 1.839). Pitch 0x827D98D8 (radians, more
  negative = looking up; 0x827D98DC = -1.3031 is probably the up limit). F7/F6 writes to the pitch were kept by the
  game (read back unchanged after 100 ms). Yaw is not in the 0x827D9880 controller block.
- FIX (raw camera, run 3): on foot, mouse deltas are added straight to yaw / pitch (0.0025 rad per count x sensitivity,
  pitch clamped to +-1.30) and the right stick gets nothing from the mouse. Each write is checked on the next poll;
  an axis the game overwrites on most polls falls back to the stick (logged). Driving unchanged (hold right button);
  the log shows whether the on-foot values move in a vehicle. F1 checkbox / keybinds.ini RawCamera = 1.
- Run 2026-11-30 12:45 (raw camera fix 1): PITCH WORKS (user: "look up and down perfectly fine"). Yaw did not turn:
  writes to 0x83B92CC8 were kept (628 kept / 39 overwritten) but the camera ignored them and the value sat at -0.785
  (-pi/4) at both reports - it is an output copy, not the source. Per rule 3 (fix failed): no third guess. Yaw put
  back on the stick (left/right works again as before); pitch stays raw. Options for yaw are in PLAN.md.
- Heading search (yaw problem, budget 2-3 runs; this is diagnostic 1): F11 records memory + the heading copy at each
  press; survivors must fit the copy as an angle (rad / deg, +-) or a rotation P*cos + Q*sin. F7 writes "+0.5 rad"
  into them and bisects by 64-byte blocks; success = copy follows, or unwritten candidates follow (recomputed from
  the source). Output: log + heading_candidates.txt.
- Run 2026-11-30 12:54 (heading search 1): 1.75M changed -> press 3 -> 1 rotation candidate at press 4 -> 0 at press
  5; even the known mirror 0x8370E438 failed the radians fit at press 3. Theory: the camera was still easing to a
  stop while the 519 MB snapshot was copied, so memory and the copy disagreed (step 1 was 2.81 rad). Diagnostic 2:
  wait for the copy to be still 300 ms, reject a press if it moves during the snapshot, looser fits (3%, rad 0.035),
  rotation fit gets an orbit offset from press 5, a press that leaves 0 candidates is dropped instead of wiping them.
- Run 2026-11-30 13:01 (heading search 2): the settle wait worked - 2.48M -> 146 candidates fitting the copy over 7
  presses (145 rotation, 1 radians), but writing all 146 at once did not turn the camera and the game overwrote every
  one (0 kept): all outputs. The source is not a plain angle / rotation we can see. Search parked (budget used).
- FIX (yaw feedback loop): the mouse moves a target heading 1:1 (same 0.0025 rad/count x sensitivity as pitch); each
  poll the right stick X is set from the gap between target and the copy 0x83B92CC8 (full stick at 0.35 rad, 80 ms
  velocity damping, lag capped at 1.5 rad, follows camera resets, gives up if the copy doesn't move under stick).
  The log every 10 s: average / max lag, % full stick, fastest turn rate - the tuning data for the next run.
- Run 2026-11-30 13:06 (yaw loop fix 1): user: "felt like the joystick". Log: lag avg 0.9-1.06 rad, max 1.5 (the cap),
  stick at full 72-83% of polls - the camera can't keep up: the game's own top turn speed for the stick limits it, so
  any stick-based method feels like a stick. Fix failed -> stop and reassess (PLAN.md): raise the game's turn-speed
  limit (in-game look sensitivity option, or the camera tunable in its tables) so the loop has headroom.
- Run 2026-11-30 13:10 (in-game look sensitivity maxed): lag avg 0.83 rad, full stick 69% - barely better.
- misc.vpp_xbox2 format (VPP v3, big-endian): header 0x154 files, 0x15C dir size, 0x160 names size; 28-byte entries
  (name off, ?, offset, hash, size, compressed size, parent) at 0x800; names and data 2048-aligned; flag 1 = each
  file is its own zlib stream, packed one after another, each 2048-aligned (offsets are uncompressed positions).
- camera_free.xtbl: fast_pan_horizontal_multiplier 7.5, vertical 4, slow_pan 0.7 / 0.6, zoom 0.25, fast_pan_input_
  threshold 0.50, accel_scale 0.75 rad/s/s, decel_scale 10, hpan_threshold 0.15, vpan 0.20; also follow_aggression
  default_swing_rate 0.02526, pitch_reset_time 1.3. Past half stick the camera only speeds up at 0.75 rad/s/s - the
  joystick feel. aim_assist.xtbl: steering 0.4 / 0.6, slowing 0.9 (may fight the mouse later).
- FIX (yaw loop fix 2): find the parsed table in memory (7.5 with 0.75, 10, 0.7, 4 within 64 bytes) and set accel and
  decel to 100 (instant), hpan_threshold to 0. Logged with the surrounding values.
- Run 2026-11-30 14:41 (tunables patch): found at 0x827D9340 (accel 0x827D9354, decel 0x827D9358). Lag avg dropped
  0.8 -> 0.03-0.38 rad; user: "wobbles, 50/50 on mouse feel". Causes: per-poll velocity noise (several pad polls
  per frame: "fastest turn" 15-61 rad/s readings) feeding the damping, gain too high, and the slow/fast pan kink at
  half stick. Tuning 1: velocity per game frame, damping 120 ms, full stick at 0.6 rad, 0.01 rad dead band,
  fast_pan_input_threshold 0.5 -> 0.05; log counts stick reversals (wobble measure).
- Run 2026-11-30 14:44 (yaw tuning 1): "still wobbles the same"; 20 stick reversals in 10 s - softer gain did not
  change it, so the loop gain theory was wrong. Theory (unchecked): with accel/decel instant the camera copies every
  per-poll jitter of the stick; the 0.75 ramp used to hide it. PARKED by the user (budget 4 runs, used ~10).
  Default back to the joystick emulation for both axes; everything kept behind RawCameraExperimental = 0 (F1
  checkbox). The tunables patch only runs when that is on. Next if resumed: one run with a direct mouse-speed ->
  stick mode (no feedback) vs the loop with a per-frame trace.
- Invalid function pointer 0x8241CD70 (from 0x8241C040) - SOLVED by reading the code, no runs. sub_8241BE28 calls
  sub_8241CD40(r3 = &out1, r4 = &out2, r5 = 0), a tail-jump switch: lwzx from the table at 0x8241CD58, mtctr, bctr.
  The 6-entry table is followed by case 0's code (store 4 to *r3, 5 to *r4, return); XenonRecomp took table + code
  as one bogus function sub_8241CD58, so 0x8241CD70 had no entry and every call was skipped. The caller then used
  the never-written stack slot 84(r1) as an index for "stwx r24" - a stray memory write on every call (possible
  source of random corruption). Scanning all 79 bctr tables in ppc/ found two more of the same shape (not yet seen
  in logs): 0x8257AE90 (table 0x8257AE28, returns 405) and 0x823FD698 (table 0x823FD680, returns 0x82831C18).
  Fix: main.cpp registers hand-written versions of the three cases in the function table at start-up (skipped if
  a regenerated ppc/ already has them). The proper long-term fix is listing them in recomp/functions_fix.toml.
- Run 2026-11-30 14:55 (switch-case fix): OK, 90 s, exit 0, 2700 frames; no "invalid function pointer" line any more
  (function table 33269). Only "!!" line is the C++ exception ExTerminateThread uses to end a thread (expected).
- Depth-clear workaround replacement (budget: 2 diagnostic runs + 1 fix). Read first: the pipeline cache key was an
  XOR of shifted fields - depthCtl << 32 overlaps colorMask << 52, topo << 56, rect << 60, cull << 61 - so two
  states could share a key and the clear rect could get a pipeline with depth writes off. THEORY, unchecked.
  Run 1 (fix + diagnostic batched): pipelines now keyed by the full state (exact compare); the old key is still
  computed and any collision is logged ("OLD PIPELINE KEY COLLISION"); the workaround is OFF by default
  (--depth-clear-workaround brings it back); each clear rect (first 12) logs mode, masks, alpha test, colour /
  depth target pointers + sizes, window, scissor, pso; the 3 draws after it log their depth target.
- Run 2026-11-30 15:09 (diagnostic 1): right half broken again with the workaround off (screenshot: sky / black
  where the far buildings and ground should be, from screen x ~800). NO old-key collisions logged -> the pipeline
  key theory was wrong (the exact keys stay - they are correct anyway). The 12 logged clear rects were all loading-
  screen frames (untiled, window 0,0), so they say nothing about the tile clear.
- Diagnostic 2: in tiled frames (a draw with non-zero window offset this or last frame, after frame 300) the first 16
  clear rects log their corners mapped to our target (VTE scale/offset, + window offset only if vtx_window_offset_
  enable) against their scissor (which always gets the window offset). Theory to check: the corners land outside the
  scissor, so the rect draws nothing, while the workaround clears the scissor itself and so works. Workaround is ON
  again by default for this run (--no-depth-clear-workaround to test without).
- Run 2026-11-30 15:33 (diagnostic 2): right half broken again - my "workaround back on" edit had silently not
  applied (log: "workaround off"); fixed now (g_depthClearWorkaround = true, checked in the source). The data still
  answers the question: the tile-2 clear (mode 5, window -800,0, vertex window offset on) maps to -800.5..479.5 and
  its scissor is 0..480 -> INSIDE the scissor, same depth target object (800x736) as the tile-1 draws. So the
  "corners outside the scissor" theory is ruled out too. Other facts: tile clears are mode 5 (colour mask 0),
  depthctl 0x8777 (stencil on, z ALWAYS + write, stencil zpass REPLACE), z = 0, VTE 0x300.
- DECISION (rules 3/5, user agreed up front): both diagnostics used, cause not found -> the workaround is the
  permanent fix (default on, --no-depth-clear-workaround to test). Open leads if ever resumed: the PS bound for
  mode-5 draws (discard / alpha test state left over from colour draws?), and whether SV_Depth from that PS is
  what fails - test by a depth-only PSO with no PS for mode 5. Parked.
- Sleeve flicker resumed 2026-11-30 (budget: 2 diagnostic runs + 1 fix, then park/keep). Read first: texture lookup
  only uses a resolved image when the texture address EXACTLY equals a resolve's start page; a texture that points
  inside a resolved image, or at memory a resolve wrote (resolves are not written back to guest memory), is decoded
  from guest memory instead (stale / zeros -> could be black). THEORY, to check.
  Diagnostic 1: during the F9 pixel-log frames, every texture slot of ps 73D0D14B logs address, format, size, source
  (exact resolve / INSIDE a resolved image / guest memory) and a checksum + non-zero count of its first 4 KB.
- Run 2026-11-30 15:44: no data (F9 not triggered, ps 73D0D14B never drawn) - not counted. User video (intro
  cutscene, 161 s): frame-by-frame, the WHOLE scene's lighting / shadowing changes for single frames (car interior
  suddenly lit, hair suddenly dark, then back) - the sleeve flicker is one case of a general lighting / shadow
  flicker (user: "lighting and shadows"). Shadow maps seen in the logs: 960x960 depth targets cleared every frame.
- Diagnostic 1 (replaces the sleeve-only texture log): F9 now also logs 40 frames of per-frame resolve stats: each
  resolved image written (W colour / D depth), sampled after this frame's copy (S) or BEFORE it (O = last frame's
  image), and textures pointing inside a resolved image (I = read from guest memory). F9 works even with the mouse
  captured (uses the window centre) and logs "F9 pressed".
- Run 2026-11-30 15:57 (diagnostic 1, 14 F9 presses, 560 frames of resolve stats, video of the same run): NO frame
  ever sampled a stale (O) resolved image or missed one (I). Video flickers at title frame ~4368 fall inside the
  logged burst 4373-4412, whose resolve pattern is identical every frame -> the resolved-image theory is RULED OUT.
  Side findings: (1) 6 resolves at 0F8B0000..0F8D8000 (32 KB apart = 6 cube faces) every 12 frames, never sampled
  as 2D - GetTexture returns a null (black) texture for ALL cube and 3D textures ("not yet"), so reflections / any
  cube-map lighting are missing entirely (constant, not the flicker; user also notes the car fire / explosion has no
  effects - separate). (2) shot changes switch the shadow setup (112FA000 depth copy 1 -> 2 per frame).
- Diagnostic 2 (last): same F9 bursts also log per frame the number of draws per (vs, ps) pair as the change from the
  previous frame, plus skip reasons per frame. A flicker frame should show a lighting draw missing / extra / skipped.
- Run 2026-11-30 16:06 (diagnostic 2, 19 F9 bursts = 760 frames, video): no draw was skipped in any logged frame
  (skip counts all 0). Flickers found in the video (title frames ~4018, 4459, 2528, 4564, 4780, 2851, 3207); two fall
  inside bursts: 4018 is a camera cut (draw list changes completely, expected) and 4560-4572 shows a perfectly regular
  3-frame cycle with nothing extra or missing around 4564. So the draw list does not change on flicker frames -> the
  difference is inside the draws (constants / texture contents), not which draws run. Theory still open.
  Facts found: the game renders a cube map round-robin, 2 faces per frame (resolves 0F8E0000/0F942000,
  0F9A4000/0FA06000, 0FA68000/0FACA000 in turn, drawn with vs 18186029 ps 76B811BB / 67ADA579), plus 6 faces every
  12 frames (0F8B0000..0F8D8000); all cube / 3D textures are bound as null (black) today.
- DECISION: both diagnostics used, cause not found -> lighting flicker PARKED (as agreed). Next feature suggested:
  cube / 3D texture support (a known gap, visible payoff, may also matter for lighting). The F9 per-frame logs stay
  (they only run after F9).
- Cube maps (2026-11-30, budget 2 runs): read first - the translator already declares TextureCube / Texture3D and
  maps cube coordinates (XeCubeDir); only the renderer returned null SRVs. Implemented: GetCubeTexture - faces at
  base + k * stride, stride = 32x32-block-aligned face size, 4 KB aligned (Xenia array-slice layout). If face 0 is a
  resolved image, the 6 resolved faces are copied on the GPU into a cube (rebuilt when any face's write counter
  changes); otherwise faces are decoded from guest memory once (B8G8R8A8). Base level only. 3D textures still null
  but each distinct one is logged. Log: "renderer: cube map ... faces found" per cube (first 64).
- Run 2026-11-30 21:49 (cube maps): works. User: "Julius's coat has more shine", otherwise little change (reflections
  are subtle in SR1). Cube maps seen: 0F8B0000 128x128 and 0F7F0000 256x256 (resolved, all 6 faces), 0F8E0000
  448x448 (resolved round-robin, 2 faces a frame - complete after 3 frames), 05B23000 768x128 DXT1 from disk (not
  square - now left black instead of an invalid D3D12 cube; meaning unknown). No 3D textures used at all -> 3D
  support not needed. Done (1 of 2 runs).
- Fire / explosion effects missing (2026-11-30; budget 2 diagnostic + 1 fix). Read first: no draws are skipped
  (skip counts all 0 except resolves); memexport ruled out earlier (0 of 423 shaders). Lead: point sprites - the
  translator ignores the vertex shader's point-size export and the renderer draws point lists (prim 1) as 1-pixel
  points; Xenos expands them to quads. THEORY. Diagnostic 1: draws counted per primitive type (logged every 300
  frames) and the first 24 point-list draws logged (shaders, point size registers 0x2280-2282, blend, depth).
- Run 2026-11-30 22:01 (effects diagnostic 1): primitive types used: strips (6) ~97%, lists (4), fans (5), rects (8),
  points (1) ~48 per frame; NO quads (13) or lines. Every logged point draw is the clear vertex shader 14432978 with
  colour mask 0 and depth off, one point each = occlusion queries (light coronas; the queries are answered "visible"
  by our fake, like Xenia). So point sprites are NOT the particles -> theory ruled out (run 2 logs any other point
  shader pair to be sure).
- Diagnostic 2 (last): F9 over the place the fire should be. The F9 pixel log already lists every draw that COVERS
  the pixel (depth/stencil off) and whether the real depth/stencil test rejects it, plus the draws that changed the
  colour - an effect draw that covers but never changes the colour shows its blend / depth state.
- Run 2026-11-30 22:06 (effects diagnostic 2): 4 F9 presses during the fire / explosion. No other point-list shader
  pair appeared (points = occlusion queries only). At each fire pixel the draws that cover it but change nothing are
  the same scene groups every time: depth-rejected world draws (depthctl 00708767), a stencil-EQUAL-0 group with
  depth off (ECD7C7F2 / 8B4293E1 / 32E1EE5B / 408DD27B, depthctl 1C700261 - correctly rejected where geometry wrote
  stencil) and a few that pass with ps 78C752EB. No unexplained draw identified -> cause NOT found; PARKED as agreed.
  Leads if resumed: (1) a small 320-pitch surface (04000140) is rendered and resolved to 0FD2C000 three times a frame
  and sampled 3 times, then composited onto the scene (ps 656E8E5A) - looks like a reduced-resolution effects /
  particle buffer; the F9 pixel log maps screen pixels to full-size targets, so draws into that buffer were never
  examined. (2) the probe list does not show blend state - add it, and look for additive-blended draws.
- Effects resumed 2026-11-30 22:08 - user budget: 3 more runs. Run 1 (diagnostic): the F9 pixel log and probes now
  scale the screen pixel for reduced-size targets (surface pitch < 1280), and on the first F9 frame every draw into
  such a target is listed (first 150): surface, size, shaders, primitive, count, blend, depthctl, colour mask,
  stencil, alpha test, and its textures (R = resolved image).
- Run 2026-11-30 22:16 (effects run 1 of 3): the 320-pitch surface (04000140, 320x256) is NOT an effects buffer - it
  is where the reflection cube faces are rendered (vs 18186029 / ps 76B811BB etc., resolved to the cube faces);
  960x960 is the shadow map, 640x384 only gets clears. Lead (1) ruled out. At the fire pixels the full-size probes
  again showed only scene draws; see-through candidates there: DB37A004 / ps D78BF1F0 (depthctl 1C700263 = depth
  test on, writes off) - rejected by depth in 3 of 4 presses - and FF1A62BA / ps E3E6F940 (1C700261).
- Run 2 (diagnostic): on the F9 frame every see-through draw (depth writes off, not opaque blend) into a full-size
  target gets an occlusion query around the REAL draw; logged with shaders, blend, depthctl, alpha test, textures and
  the number of samples that survived. Effects drawn with 0 samples = killed by depth / stencil; samples > 0 but
  nothing visible = blend / alpha / texture problem.
- Run 2026-11-30 22:22 (effects run 2 of 3): on all 4 F9 frames (fire + explosion) only 3 see-through draws in
  full-size targets: the full-screen additive glow (7FA88DE1 / 78C752EB, texture 0FD2C000, 921600 samples) and two
  tiny untextured draws (FD454B65 / 048BD108). No fire / smoke draws exist to be hidden; no file failed to open.
  Theory: the game's effects system never submits them (CPU side). Run 3 (user's choice, broader): occlusion count
  every draw that skips depth writes OR blends OR alpha-tests, into ANY target, on the F9 frame.
- Run 2026-11-30 22:28 (effects run 3): no F9 press reached the game (second time) - no census data, not counted.
  The census now also runs automatically every 200 frames from 2400 to 4400 (intro fire / explosion), no key needed.
  User's last budgeted run for effects.
- Run 2026-11-30 22:35 (effects run 3, automatic census at 11 frames): CORRECTION - runs 1-2 only looked at targets
  with pitch >= 1280, but the scene is rendered in 800-wide tiles (surface 0C810320), so they missed almost
  everything. With all targets: 1000-2000 see-through draws a frame. Candidates for fire / glow (additive,
  depth writes off): 4B3528FF / ps 3E4E7BBD (SRC_ALPHA+ONE, texture 01BA6000 128x128) and 3C982A2B / ps 048BD108
  (SRC_ALPHA+ONE, untextured, 10 draws every other frame) - EVERY one drew 0 samples; also 0: 6BF5F8BA / C91C1229,
  790BE3AD / 132C4AFB, 132ADDE0 / 739EF559, 18186029 / 76B811BB. Other additive draws do draw (AC5F5CA5 / C11E81DA,
  73ECCC8F / A9564BE7, CAFA6EAC / 5676368B ...). Cause of the zeros unknown: no evidence-based fix yet.
- Run 4 (user's final run, diagnostic): each census draw also gets a coverage query (same draw, depth / stencil and
  colour writes off) before the real one: "covers N, drawn M". covers > 0 and drawn 0 = killed by depth / stencil;
  covers 0 = it lands outside the target (position / window offset / culling problem).
- Run 2026-11-30 22:59 (effects run 4, coverage census): the additive fire / glow candidates COVER NOTHING even with
  depth / stencil off: 4B3528FF / ps 3E4E7BBD and / 7CB64DA9 (cover 0 in all 14 draws), 3C982A2B / 048BD108 (16
  pixels over 55 draws), 18186029 / 76B811BB in the cube-face target (cover 0 in 583 draws), 790BE3AD, 132ADDE0.
  So NOT depth: they are culled or land outside the target (the coverage pass keeps the draw's cull mode, so culling
  is not excluded). Many other draws cover pixels but are fully depth-rejected (normal for hidden objects, e.g.
  5C35E75C / A9564BE7, 908B8F03 / CF922E48) - not judged. User: fire light flickered and cast a buggy shadow; shadows
  "look inverted". Budget used; next (needs a run): .\test.ps1 -Seconds 300 -Extra "--no-cull" - if the fire appears,
  culling (winding) is the cause; if not, the positions are (vertex shader / viewport for these draws).
- Run 2026-11-30 23:24 (--no-cull): log confirms "culling off"; the fire / glow draws STILL cover 0 pixels with depth,
  stencil and culling all off (4B3528FF x2 ps, 3C982A2B / 048BD108, CC84C997 / 8A518DB0 140 draws, 2FFE0249 /
  B598052A, 41F6E444 / E420E63E). User: no visible change. -> culling RULED OUT: these draws' vertices end up off
  screen or degenerate, i.e. a vertex-side problem (vertex fetch format, the vertex shader's maths, or the
  viewport / VTE mapping for these draws). PARKED (budget used). Next step if resumed: read back the transformed
  positions of one of these draws (e.g. CC84C997) and translate its vertex shader to look for an unsupported
  instruction or fetch format.
- Effects, option 1 (user budget 5 runs) - read first (no run): translated the effect vertex shaders locally
  (/tmp/xlate driver around xenos_hlsl.cpp). The zero-coverage effects (CC84C997, 41F6E444, 2FFE0249, 4B3528FF,
  3C982A2B) are camera-facing particle quads: position = float3 at fetch offset 0, colour = 8_8_8_8 normalised
  (swizzle zyxw), size = float, and an 8_8_8_8 UNNORMALISED (integer) dword holding uv + corner (r1 = byte * c255.y +
  c255.x; corner offset = r1.wz * size along camera axes c11 / c12 / c13). The working effects (AC5F5CA5, 73ECCC8F)
  use 2_10_10_10 and 16_16 instead - so 8_8_8_8 (colour alpha or the corner bytes) is the common factor. Note: the
  coverage pass runs the real pixel shader, which applies alpha test (GREATER 0.012) - so "covers 0" can ALSO mean
  every pixel was discarded for alpha 0 (e.g. vertex alpha read from the wrong byte), not only off-screen.
  Run 1 (diagnostic): the first 2 draws of each of those vertex shaders log raw vertex dwords (endian-swapped),
  indices, fetch constant, alpha test state and VS constants c4-7, c10-14, c255.
- Run 2026-11-30 23:51 (effects option 1, run 1): vertex data decoded by hand. The 8_8_8_8 bytes are read in the
  RIGHT order: the corner dword gives uv (0,0) (1,0) (0,1) (1,1) in x / y and rotated corner offsets in z / w, and
  c255 = (-1 or 1, 1/127, ...) maps them correctly. Colour is FFFFFFFF (white, alpha 1). But the particle SIZE float
  (dword 4; dword 5 for 4B3528FF) is exactly 0.0 in every logged particle of every zero-coverage shader -> corner
  offset * 0 = every quad collapses to a point = covers nothing. Some vertices past the first particle look
  half-written (e.g. pos 0 / 4.3e-41 / 2). Theory: the game writes particle sizes (or the whole buffer) AFTER
  submitting the draw, and we copy the vertex data when we process the draw - too early (on the 360 the GPU reads it
  later). Run 2 (diagnostic): re-read the size dword at the end of that frame and the next two.
- Run 2026-12-01 01:15 (effects run 2): the size dword stays 0.0 through the end of its frame and the next one (then
  the ring buffer reuses the memory for other data) -> NOT a timing problem: the game itself writes 0 sizes. So the
  CPU-side particle code computes 0 - possibly a recompiled instruction behaving differently (VMX / float maths).
  Run 3 (diagnostic): hardware data breakpoints (DR2 / DR3, both views of physical memory) on one particle size
  dword; every write logs the value and the writing game function's call stack (first 80).
- Run 2026-12-01 01:22 (effects run 3; log in saintsrow_log_1.txt - a second 2-second launch overwrote
  saintsrow_log.txt): the particle vertices are written by sub_82248360 (called from 8217D5C8 <- 82190058 ...,
  several game threads). Reading it: 4 vertex types (stride 20 / 28 / 24 ...); per particle it reads a 32-byte input
  record (+0 pointer to the particle's geometry, +8 colour bytes, +12 SIZE float, +20 a float compared against
  thresholds) and copies the size straight into the vertex -> the size is already 0 in the input record, i.e. the
  particle simulation upstream produces 0. (For 4B3528FF the packed 2_10_10_10 normal is also 0 - computed here from
  vrfin / vctsxs / vslw / vsel; a second suspect if the size is fixed.)
- Run 4 (diagnostic): effects_diag.cpp overrides sub_82248360 - logs type, record array, count and the first 3
  records of the first 12 calls, and on the third call puts a hardware write watch on record 0's size field
  (WatchGuestWrite) to name the code that computes it.
- Run 2026-12-01 01:29 (effects run 4): input records (32 bytes): +0 8, +4 pointer, +8 colour bytes (FFFFFFxx),
  +12 SIZE, +16 -0.0, +20 1.0. The sizes are NOT zero here but tiny: 0.0003 - 0.012 (world units = metres, so 0.3 -
  12 mm quads -> no pixels). Writer: sub_8217D5C8 (particle update, several game threads):
  size = envelope(age) * emitter[+68], envelope = fade in / out from emitter[+96] / [+100] against the particle age
  (f29), 0..1. So either the emitter's size parameter (+68) is ~100x too small or the age / envelope maths is off -
  the earlier "0" sizes are particles at age 0 (envelope 0). Emitter data comes from binary effect files
  (data\maps\Effects, "$Emitter" lists), not a text table we can check by eye. Cause not pinned down with 4 of the 5
  budgeted runs; PARKED. Next if resumed: log the emitter block (r28 in sub_8217D5C8: +68 size, +96 / +100 fade
  times, +104 / +108) and the particle age, and compare with Xenia (installed next to the kit) - e.g. a Xenia run
  dumping the same record memory. The hardware watch is removed (it trapped on every write); the record log stays.
- Shadows (option 2, user budget 5 runs), 2026-12-01. User video (intro -> first mission, 301 s): in gameplay the
  characters cast NO shadow on the ground at all (player standing on the street / in the park), scenes look flat;
  the shadow maps ARE rendered (960x960 depth, copied every frame to R32_FLOAT images 112FA000 / 10BCA000 and
  sampled). So the shadow test in the sampling shaders comes out "lit" (or the map holds the wrong values).
  Run 1 (diagnostic): every distinct (pixel shader, slot) that samples a depth copy is logged with its fetch
  constant (format, clamp, filter), and the first depth copies after frame 600 are read back: min / max / mean,
  % exactly 0 / 1, and the middle row - to compare with the comparison maths in those shaders (read here after).
- Run 2026-12-01 01:54 (shadows run 1): 24 pixel shaders sample the shadow map 112FA000 (960x960) in slot 15, fetch
  format 23 (k_24_8), clamp-to-border, linear. Read 448FC2F7 (translated locally): inside "if (XeBool(128))" it
  takes the fragment's light-space depth d = max(r5.y, c254.x) and 4 taps t of the map's .x, lit = (d >= t) each,
  blended bilinearly -> reversed-Z convention (larger = nearer the light). Our R32 copy gives the depth in .x, as
  the shader expects. The read-back went to the wrong image (10BCA000 = the 800x720 scene depth, 0.001-0.077, fine).
  If the 960 map held only its clear value (0 = far in reversed Z) every fragment would be "lit" - the symptom.
  Run 2 (diagnostic): read back 112FA000 itself; at each depth copy log how many depth-tested / depth-writing draws
  went into that depth target since its last copy; log bool 128 and c254 at the shadow-sampling draws.
- Run 2026-12-01 02:05 (shadows run 2): bool 128 is ON at every shadow-sampling draw (shadows enabled). The copies
  that reached 112FA000 after frame 600 came from the SCENE depth target (EDRAM base 920, 800x736, tile rects
  0-800 / 0-480, "0 depth-writing draws since last copy") - the read-back holds scene depth (0.002-0.077), not a
  shadow map. The real shadow-map resolve (seen once early: RB_SURFACE_INFO 0F0003C0 = pitch 960, RB_DEPTH_INFO
  00010000 = EDRAM base 0, dest 112FA000 pitch 960) did not show up among the logged copies. Theory: in gameplay the
  960 shadow-map copy is skipped or reads the wrong depth target, so the shaders compare against scene depth ->
  everything "lit". Run 3 (diagnostic): log EVERY depth resolve after frame 600 (first 40) - registers, rect, the
  size reference and depth target it resolves to, draw counts, and whether it was copied or SKIPPED.
- User (02:08): too many test runs, not enough fixes - fair: rule 3 says 2 diagnostics then a fix. Run 3 is now the
  FIX (batched with the resolve log, rule 4). Read: resolves whose destination lies inside an existing resolved image
  are redirected into it as a "tile" (written for the 2-tile colour copies). Nothing checked that it is the same
  image, so the scene depth copy whose destination falls inside the 960x960 shadow map's 3.6 MB was redirected into
  112FA000 - matching run 2 (112FA000 receiving 800-wide scene tiles). Fix: redirect only when the destination pitch
  and kind (depth / colour) match; every redirect decision after frame 600 is logged (first 20).

## Shadows run 3 result + run 4 fix (2026-12-01)
- Run 3 (a02dbf1) WORKED for the shadow map itself: 112FA000 is now a real 960x960 light-depth image from its own
  960x960 depth target (41 z-writes; 93% cleared to 0, casters up to 0.73). No more 800-wide scene tiles in it.
- User video: ground is lit (warm) with shadows when looking down; looking ahead, nearby ground is grey/unlit.
- Read 448FC2F7 (and siblings): besides the slot-15 shadow test (bool128), a bool130 block multiplies the sun term by
  `1 - saturate(c14.w*(c14.y - r7.z)) * (1 - tex14.x)` - a projected mask whose effect fades in toward the camera.
- Log: slot 14 is NEVER set by the game (fetch 00000000 ... type 0) for 28 of these shaders -> we bound the black
  null view -> mask 0 -> no sun near the camera. Far ground (camera pulled back when looking down) is past the fade -> lit.
- Fix (run 4): unset 2D fetch in slot 14 gets a 1x1 WHITE stand-in (= no attenuation). Logs bool130 and c14.
  Theory status: strong (explains view-dependence), confirmed or not by this run.

## Shadows run 4 result - PARKED (2026-12-01)
- Run 4 (white stand-in for slot 14) did nothing: log shows bool130 = 0 for every one of those shaders, so the
  slot-14 mask branch never runs. Theory disproved; change reverted.
- What run 4's log DID explain: the bool128 shadow test is faded by c14 = (60, 125, 0.25, 0.057):
  fade = saturate(0.25 * (60 - r7.z)) -> full strength within ~56 units of the camera, off beyond 60.
  So "looking down = lit" is just the ground being > 60 units away (shadow test switched off), and "looking ahead =
  dark" means the shadow test returns IN SHADOW for nearly all near ground, though 93% of the map is cleared (0).
- Kept: run 3 fix (shadow map no longer overwritten by scene depth) - real gain.
- Next lead when resumed: per-pixel readback for one near ground pixel of ps 5BA08A82/448FC2F7: receiver d
  (r5.y), shadow UV (r5.z, r5.x) and the 4 texels it fetched. That says directly whether d, the UV or the map is wrong.
