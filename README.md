# Saints Row PC port

**Saints Row (2006, Xbox 360) running natively on Windows - no emulator.**

The game's Xbox 360 code is statically recompiled to x64 with the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk)
(v0.15.0), then patched with our own game fixes, a keyboard and mouse layer, PC graphics options and SDK patches.

> **Status: work in progress.** Test builds are going out to a small group of testers. Expect bugs, and please report
> them. **This repository holds no game data: you need your own copy of the Xbox 360 game.**

## Before and after

Same street, same build. Left: the settings the Xbox 360 ran (1280 x 720, 16:9, no anti-aliasing, the game's own
shadow map). Right: PC settings (4K internal resolution, FXAA, sharp high-resolution shadows, the monitor's own shape).

| Xbox 360 settings | PC settings |
| --- | --- |
| ![Saints Row at the original Xbox 360 settings](docs/screenshots/before_xbox360_settings.jpg) | ![Saints Row at PC settings](docs/screenshots/after_pc_settings.jpg) |

Click either picture for full size.

## Features

- **Native Windows build** - recompiled, not emulated: DirectX 12, 64-bit
- **Keyboard and mouse** - full controls (Saints Reborn's layout), mouse camera, and keyboard button prompts drawn into
  the game's own UI
- **Resolution and picture** - internal resolution up to 4K, aspect ratio from Auto (your monitor) up to 32:9,
  anti-aliasing (Off / FXAA / FXAA Strong), shadow quality, depth of field, all in OPTIONS > DISPLAY
- **Frame rate** - unlocked (or capped in OPTIONS > DISPLAY), smoother frame pacing, faster GPU command handling
- **Fixes** - lights, flares and car lights correctly hidden behind buildings; glasses lenses showing; null-pointer
  reads no longer crash the game; laptops with two graphics chips use the faster one
- **Tester tools** - `Play.bat` finds your game copy and checks the PC; `Report a problem.bat` bundles logs and PC
  details into one zip for a bug report

What's being worked on next (remaining stutters, frame rate, true widescreen) is in [docs/ROADMAP.md](docs/ROADMAP.md).

## Playing a test build

1. Download the newest test build zip from [Releases](https://github.com/Lewis-Allen-2001/Saints-Row-Recomp/releases)
   (when one is posted) and unzip it.
2. Double-click **Play.bat** and point it at your game's `.iso` or `default.xex`.
3. Full instructions and controls are in `README.txt` inside the zip.

**Needs:** Windows 10 or 11 (64-bit), a DirectX 12 graphics card, and a processor with AVX2 (Intel 4th generation /
AMD Ryzen or newer).

Found a bug? Run **Report a problem.bat** and attach its zip to a
[new issue](https://github.com/Lewis-Allen-2001/Saints-Row-Recomp/issues/new?template=bug_report.md).

## Legal

This is a fan project, not affiliated with or endorsed by Volition, THQ, Deep Silver or Microsoft. No game code or
assets are distributed: the C++ the SDK generates from the game's executable is derived from the game, so it's
generated locally on your machine and never committed (nor are game files, `rex/assets/`, build output or
`kbm_glyphs.bin`). Credits for the tools and research this builds on are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Building and testing (developer)

Needs Windows 10 or 11 (64-bit) with:

- Visual Studio 2022 or its Build Tools, with "Desktop development with C++" (this brings CMake and Ninja), and git
- Clang 22 or newer, which the SDK needs since v0.15: `winget install --id LLVM.LLVM --exact --version 22.1.8`
- your own copy of the game, extracted

Then, in a PowerShell window in this folder:

- `.\rex_test.ps1` pulls, builds the SDK (with `rex\sdk-patches`, first time / when they change) and the game, runs
  it and writes `rex_test_summary.txt`. Options: `-Seconds 300`, `-GameArgs '--name=value'`.
- `.\rex_setup.ps1` does the build and run on its own (`-Game <folder>`, `-Sdk <folder>`, `-Clang <folder>`,
  `-NoRun`).
- `--saintsrow.profile_log=true` turns on the built-in sampling profiler (busy threads and functions in the log every
  10 s) and a log line for every frame over 20 ms that says what took the time.
- Branch `sdk-0.10` is the last version on SDK v0.10.0, kept as a backup. It has its own SDK and build folders, so
  going back with `git switch sdk-0.10` is quick.

## Test build for friends

`.\package.ps1` (after a build) makes `dist\SaintsRowPC-test-<date>-<commit>.zip`: the exe, the SDK DLLs, default
settings, `Play.bat` (asks for the tester's own game folder, checks the PC, makes the keyboard button pictures) and
`Report a problem.bat` (zips the tester's description, newest logs, settings and PC details onto their Desktop).
Tester instructions: `package/README.txt`.

## Layout

- `rex/src/` - our code: game fixes, frame rate, aspect ratio, resolution, options menu rows, keyboard / mouse
  layout and button prompts, native memcpy / memset, profiler. `sdk.h` holds most of what depends on
  the SDK's version (settings, calling game functions, memory), which keeps the next SDK update smaller.
- `rex/sdk-patches/` - our changes to the SDK, applied in order by `rex_setup.ps1`.
- `rex/saintsrow_manifest.toml`, `rex/saintsrow.default.toml` - codegen manifest and default settings.
- `tools/kbm_glyphs/` - draws the keyboard / mouse button pictures over the game's button textures.
- `tools/game_icon.ps1` - takes the game's own icon out of default.xex for saintsrow.exe (made locally, not committed).
- `package/` - the tester scripts and README that go into the zip.
- `docs/ROADMAP.md` - what's being worked on next and where each step stands.
- `docs/PLAN.md` - the full work log (what was tried, measured and why); `docs/SAINTSREBORN_NOTES.md`,
  `docs/REXGLUE_NOTES.md` - research notes.
- `THIRD_PARTY_NOTICES.md` - credits (ReXGlue SDK, Saints Reborn by Whompay).
