# Third-party notices

## Saints Reborn by Whompay
https://github.com/whompay/SaintsReborn - Apache License 2.0.
Ideas and game addresses from Saints Reborn are used in this project (see SAINTSREBORN_NOTES.md), currently:
- runtime/tiling.cpp - single-pass rendering (render configs at 0x827D6D38, hook on sub_82183008).
- runtime/occlusion.cpp - occlusion query GetData (sub_825D4748) and its query / report layout.
- rex/saintsrow_manifest.toml - the list of vtable-only function addresses (also found independently by our XenonRecomp run).
- rex/src/tiling.cpp, rex/src/mouse_camera.cpp - render config and camera addresses (our own code).
- rex/src/startup_settings.cpp: the game setting addresses r_set_tiling_scenario (0x827D7834) and r_shadows
  (0x827D6C90), and the idea of setting them at start-up, are from Saints Reborn by Whompay (Apache 2.0).
