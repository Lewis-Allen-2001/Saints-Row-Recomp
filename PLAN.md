# Plan

Last updated 2026-11-26. Also kept as a Claude Doc.

## Where we are

The furthest run so far reached about 2,870 frames and 950,000 draw calls, well into loading the city; the worker threads no longer get stuck.

It stopped on a GPU control register (read during the CPU-interrupt handshake) holding a floating-point value instead of a control value. So the virtual GPU is putting shader data into the wrong registers: a bug in how we read the game's GPU commands, and a likely cause of several hangs we have been chasing.

## Why we kept looping

- The GPU and Xbox system layer was written from scratch by trial and error, and each piece only got fixed after it broke. Xenia (the open-source Xbox 360 emulator) already describes how these parts behave; we should check against it.
- Every test needed a person: build, launch, press Space twice, wait, close.
- Workarounds piled up (the buffer-counter workaround may not be needed once the GPU bug is fixed).

## Steps

1. **Make testing automatic.** *(done: `test.ps1`; 3 runs gave the same crash)* `test.ps1` builds, launches, presses Start/A on its own, closes after a fixed time, and writes a short summary.
   - Done when: a test is "run `test.ps1`, say done", and two runs in a row give the same result.
2. **Check the virtual GPU against Xenia, command by command** *(in progress: handlers audited, 8 fixes)* (register writes, constant loads, command lists, waits, interrupts, tiling, events), plus a self-test with known command sequences.
   - Done when: the self-test passes and no GPU control register ever holds junk.
3. **Check the Xbox system layer the same way** (threads, events, CPU core numbers, interrupt delivery, memory).
   - Done when: every system call the game makes has been checked once.
4. **Remove the workarounds and retest.**
   - Done when: the game loads into the city with no game-specific workarounds.
5. **Get in-game.** City loaded, frames keep presenting, input moves the player (confirmed from the log).
6. **Real graphics.** Shaders through XenosRecomp, drawn with DirectX 12.
   - Done when: the city renders in the window.
7. **Sound and polish.** XMA audio, full controller support, resolution and frame-rate settings.

## Rules

1. Each change targets one confirmed cause and states what the next run should show. If it doesn't, undo it rather than stack on it.
2. After two failed attempts at the same problem, go back to the reference (Xenia) or add better logging, never a third guess.
3. Keep `FINDINGS.md` up to date: what we learned, what was ruled out, which workarounds are active.

**Status 2026-11-26:** step 3 main audit done (locks, kernel data imports, wait/sleep timing fixed). The loading
stall (command-buffer objects run out) remains. Option 2 in progress: run the game in Xenia Canary as a reference.

**Status 2026-11-26 20:11:** the "objects ran out" stall is fixed (threads had no thread id in their KTHREAD).
Starting a game now loads past the city stream. Step 5 (get in-game) in progress.

## Step 6 milestones (real graphics)
- 6a. Capture: handle IM_LOAD / IM_LOAD_IMMEDIATE, save every unique shader (local only, never committed),
      count shaders and vertex+pixel pairs. **(done)**
- 6b. Shader translator: Xenos microcode -> HLSL, tested against the captured shaders. **(done: 189/189 compile;
      runtime/xenos_hlsl.cpp; `.\test.ps1 -ShaderCheck` compiles every captured shader on the PC)**
- 6c. Minimal D3D12 renderer **(in progress: runtime/renderer.cpp, first version)**: render targets, vertex fetch, textures, draws; show the game's own final frame.
- 6d. Fix what looks wrong, frame by frame.

**Status 2026-11-26 21:20:** first real frames (title, main menu, Player Creation with text). Next: render
targets + resolves (EDRAM emulation, render-to-texture) so 3D scenes such as the Player Creation character and
the world appear.

**Status 2026-11-26 22:00:** Player Creation renders fully (3D scene, character, menu) in correct colours.
Next: confirm/implement memexport (likely face morphs), then into the game world.

## Working rules from 2026-11-27 (to stop going round in circles and save the user's runs)
1. No more screenshot guessing (highlight / skip / probe-by-colour runs). When something looks wrong, ONE diagnostic
   run with the exact tools: `--pixel-log FRAME,X,Y` (every draw that changes a pixel, with depth) and
   `--trace-shader HASH` (every instruction's result at that pixel). Read the numbers, find the instruction, fix.
2. Before asking for a run, compare the feature with Xenia's code for it (BSD, cloned at /home/claude/xenia).
   Every fix today that worked came from that comparison (stencil, cexec 13/14, packed mips).
3. Fix several confirmed gaps per run where possible (audit list below), and only ask for the shader check when the
   translator changed.
4. If a visual bug isn't fixed after 2 runs, trace it - don't theorise a third time.

## Renderer gaps vs Xenia still open (audit list, fix in batches)
- Mip levels: only level 0 of each texture is uploaded (distant surfaces shimmer / flicker - likely the floor flicker).
- Cube textures (reflections) and 3D textures: still blank stand-ins.
- Texture formats beyond 2, 4, 6, 18-20, 60 (k_8_8, 4_4_4_4, 1_5_5_5, 16-bit, float, DXN, DXT3A/5A, ...).
- Two-sided stencil: back faces use the front reference (RB_STENCILREFMASK_BF ignored).
- The vertical seam / washed-out right half: tile (window offset) handling of one of the passes.
- Sampler state from the fetch constant (filter, clamp/wrap/mirror) - all textures currently linear + wrap.

## Parked (2026-11-27)
- Cutscene sleeve flicker (pale skin over clothing): clothing ps 73D0D14BF0A5714F writes black in some frames. Not a
  CPU/GPU timing race (both --gpu-sync and --gpu-lag made it worse). Next lead when resumed: log which textures that
  shader samples in a black frame vs a good frame (resolved image or memory, address, size) - the clothing textures
  are composited at run time.

## Next (after reaching gameplay, 2026-11-27)
1. Sound: XAudio frames are discarded today - output them (PCM) and decode XMA.
2. Hair / eyebrow edges: implement alpha-to-coverage (RB_COLORCONTROL alpha-to-mask) instead of hard alpha test.
3. Sampler tables: more than 64 different per frame in cutscenes/city - allow more (smaller tables or a bigger heap).
4. Invalid function pointer 0x8241CD70 called from 0x8241C040: find what it should be.
5. Descriptor use: city peaks at ~334k of 450k per frame - share tables between draws before it runs out again.
6. Controls: smooth mouse look; check the default key layout against the game's actions.
7. Parked: cutscene sleeve flicker (see above).

## Sound status (2026-11-27 end of session)
- Done: XAudio2 output of the game's mix; XMA decoder emulation (4 MB-aligned context array, kick/lock/clear polling,
  FFmpeg XMA2 per 2 KB packet, packet-accurate loops); FFmpeg auto-download in build_exe.ps1.
- Heard: ambience (sirens, birds) and punch effects. Missing/choppy: menu music, cutscene voices.
- Last change: contexts stay enabled until locked (tested: still choppy). START HERE next session: no stereo XMA
  context has ever produced sound (music/voices are stereo) - see FINDINGS 23:45 for the exact checks. Next if still choppy: check
  output-ring accounting against the game's read offset, sample rates (many contexts say 24 kHz), and whether
  music/voices use streaming contexts (1 packet per buffer) that need different refill handling.
