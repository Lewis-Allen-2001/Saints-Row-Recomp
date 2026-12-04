SAINTS ROW - PC TEST BUILD
==========================

A native Windows version of Saints Row (Xbox 360), made by recompiling the game. This is a test build:
expect bugs, and please report them (see "Reporting a problem" below).

You need your OWN copy of the Xbox 360 game. No game files come with this build.


WHAT YOU NEED
-------------
- Windows 10 or 11, 64-bit.
- A processor with AVX2 (Intel 4th generation / AMD Ryzen or newer).
- A DirectX 12 graphics card. Up-to-date drivers help.
- The Microsoft Visual C++ Redistributable (x64). Play.bat tells you if it's missing.
- Your Saints Row (Xbox 360) game files, extracted: a folder with default.xex and a "packfiles" folder in it.


STARTING THE GAME
-----------------
1. Unzip this whole folder somewhere (not inside Program Files).
2. Double-click Play.bat.
3. The first time, choose your game folder (the one with default.xex). It's remembered for next time.
   (To choose another folder later, delete game_folder.txt.)

Keyboard button pictures are made from your game files the first time; this takes a few seconds.


CONTROLS
--------
A controller works as on the Xbox 360. Keyboard and mouse:

On foot
  W A S D        move                         Mouse          look / aim
  Left click     fire                         Right click    secondary / aim
  Space          jump                         Shift          sprint
  R              reload / pick up             F              melee / kick
  C              crouch                       E              enter vehicle / action
  Hold Q         weapon wheel (point with the mouse)
  1 - 7          pick a weapon slot (1 melee, 2 pistol, 3 SMG, 4 shotgun, 5 rifle, 6 launcher, 7 thrown)
  Middle click / V   right stick click

In a vehicle
  W              accelerate                   S              brake / reverse
  A D            steer                        Space          handbrake
  Shift          nitrous                      Ctrl           hydraulics
  Z / C          look left / right            X              look back
  Left click     fire                         E              exit vehicle
  Q              (B button)

Menus and map
  Tab            map / pause menu (Tab again closes it)
  Esc            pause menu / back
  Enter          select                       Backspace      back
  Arrow keys     D-pad                        Q / E          switch tabs
  Mouse          move the map / cursor        Mouse wheel    zoom the map
  M              pause menu

Cutscenes: left or right click skips.

The on-screen button prompts switch between keyboard and Xbox buttons depending on what you used last.


SETTINGS
--------
In the game: OPTIONS > DISPLAY has our extra rows: Shadows, Frame Rate Limit, Depth of Field, Aspect Ratio,
Resolution (needs a restart: 1280x720, 2560x1440 or 3840x2160 internal resolution).
F7 cycles the shadow quality (high / low / off).
Other settings are in saintsrow.toml (open it with Notepad; the comments explain each one).
Please don't use the F4 overlay - it can save settings that break the game; use the in-game options instead.


KNOWN ISSUES
------------
- Distant street lights / lens flares can show through buildings.
- On screens that aren't 16:9 the HUD is stretched.
- A short hitch (a fraction of a second) can happen the first time an area or effect is seen.
- Frame rate drops a bit in busy downtown areas and when driving fast.


REPORTING A PROBLEM
-------------------
Right after something goes wrong (crash, freeze, graphics glitch, controls problem...):
1. Double-click "Report a problem.bat".
2. Notepad opens: describe what happened, save (Ctrl+S) and close Notepad.
3. A zip file appears on your Desktop (SaintsRow-report-...zip). Send it to Lewis.

The zip holds your description, the newest game logs (logs folder), your settings and basic PC details
(Windows version, processor, memory, graphics card and driver). Nothing else.
If the game crashed, report it before starting the game again a few times - only the newest 3 logs are included.


CREDITS
-------
Built on the ReXGlue SDK (BSD licence, portions derived from Xenia). Some game research from Saints Reborn by
Whompay (Apache 2.0). See THIRD_PARTY_NOTICES.md and LICENSE-ReXGlue.txt.
Saints Row is (c) Deep Silver Volition / THQ / Plaion. This build contains no game data.
