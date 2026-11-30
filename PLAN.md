# Plan

Last updated 2026-11-30. Detailed history and evidence: FINDINGS.md.

## Where we are

- Boots, menus, Player Creation (both screen halves), intro cutscene, the city: walking, driving, first mission.
- Keyboard and mouse (keybinds.ini). Compiled-shader cache. 
- Sound: the game's mixed output plays through XAudio2; XMA decoding (FFmpeg) gives ambience and punch effects.
  Missing: menu music, cutscene voices (no stereo XMA sound has ever played); what does play is choppy.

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

## Current: sound (budget: 5 runs for music + voices, then check in)

Found by reading (no runs used):
- The game's XMA kick / lock / clear writes are emitted as MMIO stores (PPC_MM_STORE_U32 in sub_8260F0C8,
  sub_8260F2F0, sub_8260F5B0). The recompiler lets us define that macro, so we can see each write the moment it
  happens instead of polling every 1 ms.
- Xenia handles a kick synchronously: the write blocks until the chip has decoded, "so the game sees updated
  context data". Our 1 ms polling breaks that: the game reads offsets we have not updated yet.
- Xenia does ONE decode pass per kick (our "stay enabled" change goes the other way), sizes each pass by the
  context's subframe_decode_count, and merges its write-back so fields the game changed meanwhile survive.

Steps:
1. **Run 1 (fix + logging):** catch XMA register writes through PPC_MM_STORE_U32 and decode synchronously, one pass
   per kick; count for every context why each pass stopped (no output buffer / no input / ring full / decoder
   open failed / packet fed). Expected: sound at least as before; the log says exactly where stereo contexts stop.
2. **Run 2:** fix the stereo stop reason that run 1 shows. Expected: menu music.
3. **Run 3:** choppiness - size passes by subframe_decode_count and merge write-backs as Xenia does.
4. **Runs 4-5:** cutscene voices / loop accuracy, if not already working.

## Backlog (after sound)

1. Hair / eyebrow edges: alpha-to-coverage instead of a hard alpha test.
2. Sampler tables: more than 64 different per frame in cutscenes / the city.
3. Invalid function pointer 0x8241CD70 called from 0x8241C040.
4. Descriptors: city peaks at ~334k of 450k per frame - share tables between draws.
5. Controls: smoother mouse look; check the key layout against the game's actions.
6. Parked: cutscene sleeve flicker (clothing ps 73D0D14B writes black some frames; not a CPU/GPU timing race).
   Next step when resumed: log the textures that shader reads in a good frame vs a bad one.
7. Right-tile depth clear is a workaround: find why the game's own clear draw does not write depth.
