# Saints Row (Xbox 360) PC recompilation

A static recompilation of Saints Row (Xbox 360) to a native Windows program, built with XenonRecomp.

**This repository holds no game data.** You need your own copy of the game. The C++ that XenonRecomp generates from the game's executable (`ppc/`) is derived from the game, so it is not committed either: each person generates it locally with the scripts.

- `test.ps1`: one-step test. Builds, runs the game hands-free (presses A on its own), stops after 60 s and writes `test_summary.txt`.
- `PLAN.md`: the step-by-step plan and the rules we follow.
- `FINDINGS.md`: what we have learned, what was ruled out, and which workarounds are active.
- `runtime/`: the PC side: memory, Xbox kernel/XAM functions, virtual GPU, audio, input, window.
- `recomp/`: XenonRecomp config, function-boundary fixes and switch tables for this game.
- `patches/`: our fixes to third-party tools, applied by `setup.ps1`.

---

## Workspace notes

## What I found
- **default.xex**: title ID 545107D1, base 0x82000000, image 0x2160000 (~35 MB of code and data), entry point 0x827178B0. It's AES-encrypted with simple (non-LZX) compression. It imports only `xboxkrnl.exe` and `xam.xex`.
- **Packfiles** (`.vpp_xbox2`) use Volition VPP v3, big-endian. Some are stored as-is and some use per-file zlib. `tools\vpp_unpack.py` handles both. It was tested on `shaders` (232 files) and `misc` (2,642 files).
- **The game logic is mostly Lua**: `misc` alone has 883 plain-text `.lua` mission and cutscene scripts, plus 1,072 `.xtbl` XML data tables. Those run unchanged on PC once the engine runs.
- **There are PC leftovers**: `.vf3_pc` fonts (a cancelled PC version), which the PC build can use directly.
- **The shaders are compiled Xbox 360 GPU code**: `.fxo_xbox2`, `.vso`, `.pso`, built with the "Xbox 360 Shader Compiler 2.0". They need XenosRecomp, and possibly some adapting because they're effect files. **This is the hardest part of this port.**
- Videos are Bink 1 (`.bik`), which FFmpeg can decode. Music is `.wma`.

## Steps
1. Open **x64 Native Tools Command Prompt for VS 2022** and change to this folder:
   `cd /d "D:\SaintsRowRecomp\SR-PC-Kit"`
2. `powershell -ExecutionPolicy Bypass -File .\setup.ps1`. This builds XenonRecomp and XenosRecomp and analyses the XEX.
3. Optional: `powershell -ExecutionPolicy Bypass -File .\unpack_assets.ps1` unpacks all game data into `assets\`.
4. Decrypt the XEX to a flat image, run `python tools\find_recomp_addrs.py default.bin`, fill in `recomp\saintsrow_config.toml`, then run XenonRecomp on it. The output is C++ code in `ppc\`.
5. Then comes the long part: build the PC program around that code (memory, kernel/XAM functions, graphics, audio, input). Use UnleashedRecomp as the reference.
