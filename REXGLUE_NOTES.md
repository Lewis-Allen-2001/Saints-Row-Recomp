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
