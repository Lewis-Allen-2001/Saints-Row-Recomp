# ReXGlue SDK - first look (2026-12-01)

- **What it is.** https://github.com/rexglue/rexglue-sdk, BSD-style licence (Tom Clay; portions derived from Xenia).
  Latest release v0.12.0 (2026-11-28); "early development, expect API breaks".
- **What it does.** It statically recompiles a XEX to C++, the same idea as our XenonRecomp step, credited as based on
  XenonRecomp. It also ships a full runtime derived from Xenia:
  - kernel / xam
  - Xenos GPU with Direct3D 12 and Vulkan drivers (the command processor, EDRAM / resolves, shader translation, and a
    shader cache)
  - audio (XMA)
  - input
  - filesystem
  - UI overlays
- **Workflow.**
  - `rexglue init --project-name X --xex-path default.xex` creates a CMake project: a manifest TOML, `src/main.cpp`,
    and `src/X_hooks.cpp`.
  - `rexglue codegen` runs automatically as part of the build.
  - Game-specific fixes go in the manifest (extra functions, mid-function hooks, ABI helper addresses) and in
    `PPC_FUNC(sub_X)` overrides that call `__imp__sub_X`. That's the same override style we already use.
- **Requirements.** Windows: Visual Studio 2026 with Clang (Saints Reborn's setup uses VS2022 build tools + clang),
  CMake, Ninja. Linux and macOS are supported too (Vulkan).
- **Proof it works for this game.** Saints Reborn uses SDK 0.10.0 with a ~72k-line patch and is "fully playable".
  Their manifest is the starting point for ours: the ABI helper addresses, 21 extra functions and 4 mid-function
  hooks, all for the same default.xex.

## What moving onto it would mean for us

- **Kept:** our game-specific knowledge and overrides; the PPC_FUNC style carries over.
- **Replaced:**
  - our kernel, GPU / renderer, XMA, input and memory code, which is most of runtime/
  - all of our renderer workarounds: tiling, resolves, depth clear, cube maps, shader translation and shadows. These
    are handled by Xenia's GPU code instead.
- **Redone:** keyboard / mouse input, using the SDK's input layer. Saints Reborn's kbm.cpp shows the camera hook.
- **Risk:**
  - SDK API churn: they pinned 0.10.0 and patched it heavily.
  - The SDK's stock GPU may need some of Saints Reborn's SDK fixes before Saints Row renders right: nested indirect
    buffers, waits on memory, occlusion queries, unbound textures as white.

## Suggested next step: a spike

- Build the SDK and a bare `rexglue init` project from the user's own default.xex, using Saints Reborn's manifest
  values, in a separate folder (not touching this repo).
- Goal: does it boot to the menus / intro with the stock SDK?
- Cost: one long build on the user's PC (the SDK, then codegen and compiling the game).

# v0.15.0 (2026-12-23) - what to know when working on our code

- **Settings** have an owner and a name: `saintsrow.shadows`, `gpu.xenos.present_letterbox`, `ui.fullscreen`. In
  saintsrow.toml they're grouped under `[saintsrow]`, `[gpu.xenos]`, `[ui]`; on the command line they're
  `--saintsrow.shadows=low`. Later layers win: SDK default, title (`sr::Default`), saintsrow.toml, environment (we load
  saintsrow_options.txt into this one), command line, while running (`sr::Set`). Ours are declared with `SR_SETTING`
  and read with `SR_GET` (rex/src/sdk.h).
- **Hooks**: `REX_HOOK_RAW(sub_X)` in a file of the exe itself; `__imp__sub_X` is the original. Codegen reads them from
  `hook_sources` in the manifest.
- **Calling a game function** from our code: `sr::CallFrame` (runs on the current game thread's own registers and
  stack, puts them back afterwards).
- **Memory**: on Windows the 0xE0000000 view has its 0x1000 offset built into the mapping, so never add a guest address
  to the base by hand - use `sr::Host` or `REX_LOAD_* / REX_STORE_*`. A write to a texture from any thread tells the
  GPU by itself.
- **Code generation** is part of the build (it runs when default.xex, the manifest or the SDK changed). After an SDK
  change, compare the `DECLARE_REX_FUNC` lists of the old and new generated headers: functions only reached through
  object tables can go missing without an error.
- **Open overlays cost frames**: while one is open (F3, F4, the FPS counter), every frame waits for the window's
  thread. That's why the FPS counter is only created while it's switched on.
- **Our SDK build** leaves the Tracy profiler hooks and the unit tests out. The SDK's own setting stops at any compiler
  warning (-Werror); patch 0015 takes that out, because the PC may have a newer Clang than the SDK's authors use.
- **Disc images**: `title.game_root` can be a folder, an .iso, or an STFS / Games on Demand package.
