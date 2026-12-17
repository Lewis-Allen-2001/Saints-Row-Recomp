# Saints Row (Xbox 360) PC port

A native Windows version of Saints Row (Xbox 360), statically recompiled with the
[ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) (v0.10.0) plus our own game fixes, keyboard / mouse layer and
SDK patches.

**This repository holds no game data.** You need your own copy of the game. The C++ the SDK generates from the game's
executable is derived from the game, so it's generated locally and never committed (nor are game files, `rex/assets/`,
build output or `kbm_glyphs.bin`).

## Building and testing (developer)

Needs Visual Studio 2022 (C++ workload, clang), CMake, Ninja and git. Run from an x64 Native Tools prompt.

- `.\rex_test.ps1` pulls, builds the SDK (with `rex\sdk-patches`, first time / when they change) and the game, runs
  it and writes `rex_test_summary.txt`. Options: `-Seconds 300`, `-GameArgs '--name=value'`.
- `.\rex_setup.ps1` does the build and run on its own (`-Game <folder>`, `-Sdk <folder>`, `-NoRun`).
- `--profile_log=true` turns on the built-in sampling profiler (busy threads and functions in the log every 10 s).

## Test build for friends

`.\package.ps1` (after a build) makes `dist\SaintsRowPC-test-<date>-<commit>.zip`: the exe, the SDK DLLs, default
settings, `Play.bat` (asks for the tester's own game folder, checks the PC, makes the keyboard button pictures) and
`Report a problem.bat` (zips the tester's description, newest logs, settings and PC details onto their Desktop).
Tester instructions: `package/README.txt`.

## Layout

- `rex/src/` - our code: game fixes, frame rate, aspect ratio, resolution, options menu rows, keyboard / mouse
  layout and button prompts, native memcpy / memset, profiler.
- `rex/sdk-patches/` - our changes to the SDK, applied in order by `rex_setup.ps1`.
- `rex/saintsrow_manifest.toml`, `rex/saintsrow.default.toml` - codegen manifest and default settings.
- `tools/kbm_glyphs/` - draws the keyboard / mouse button pictures over the game's button textures.
- `tools/game_icon.ps1` - takes the game's own icon out of default.xex for saintsrow.exe (made locally, not committed).
- `package/` - the tester scripts and README that go into the zip.
- `docs/ROADMAP.md` - what's being worked on next and where each step stands.
- `docs/PLAN.md` - the full work log (what was tried, measured and why); `docs/SAINTSREBORN_NOTES.md`,
  `docs/REXGLUE_NOTES.md` - research notes.
- `THIRD_PARTY_NOTICES.md` - credits (ReXGlue SDK, Saints Reborn by Whompay).
