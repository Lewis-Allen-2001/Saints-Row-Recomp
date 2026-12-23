SAINTS ROW - PC TEST BUILD
==========================

A native Windows version of Saints Row (Xbox 360), made by recompiling the game. This is a test build:
expect bugs, and please report them (see "Reporting a problem" below).

You need your OWN copy of the Xbox 360 game. No game files come with this build.


QUICK START
-----------
1. Right-click the zip file and choose "Extract All...". Put it somewhere with about 8 GB free (not in Program Files).
2. Open the new folder and double-click Play.bat.
   (If Windows says "Windows protected your PC", click "More info", then "Run anyway".)
3. The first time, it asks for your game: pick the Saints Row disc image (.iso file) or default.xex from an
   extracted copy of the game. An .iso is copied out once (a few minutes). It's remembered from then on.
4. Say Yes to the Desktop shortcut, and start the game from there next time.

That's it - no installing needed.


WHAT YOU NEED
-------------
- Windows 10 or 11, 64-bit.
- A processor from roughly 2013 or newer (Intel 4th generation / AMD Ryzen). Play.bat tells you if it's too old.
- A graphics card that supports DirectX 12, with up-to-date drivers. Laptops with two graphics chips (Intel / AMD
  plus NVIDIA / AMD) use the faster one by themselves.
- Your own copy of Saints Row for Xbox 360, as a disc image (.iso) or extracted files. Digital "Games on Demand"
  copies need converting to an .iso or folder first. This build is made for the disc version; Play.bat warns you if
  your copy is a different version (it will probably crash).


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
Anti-Aliasing (Off / FXAA / FXAA Strong - smooths jagged edges, works at once),
Resolution (needs a restart: 1280x720, 2560x1440 or 3840x2160 internal resolution).
Shadows: Medium is the default. High has sharper shadows but costs a lot of frame rate in busy areas;
switching to or from High takes effect after restarting the game. F7 cycles high / medium / low / off.
Other settings are in saintsrow.toml (open it with Notepad; the comments explain each one).
Please don't use the F4 overlay - it can save settings that break the game; use the in-game options instead.


To pick a different copy of the game later, delete game_folder.txt (and the "game" folder, if an .iso was copied).


KNOWN ISSUES
------------
- On screens that aren't 16:9 the HUD is stretched.
- The first time an area or effect is seen, an object can be missing for a moment while its graphics are prepared.
- Frame rate drops a bit in busy downtown areas and when driving fast.


REPORTING A PROBLEM
-------------------
Right after something goes wrong (crash, freeze, graphics glitch, controls problem...):
1. Double-click "Report a problem.bat".
2. Notepad opens: describe what happened, save (Ctrl+S) and close Notepad.
3. A zip file appears on your Desktop (SaintsRow-report-...zip). Attach it to a new issue at
   https://github.com/Lewis-Allen-2001/Saints-Row-Recomp/issues (or send it to Lewis).

The zip holds your description, the newest game logs (logs folder), your settings and basic PC details
(Windows version, processor, memory, graphics card and driver). Nothing else.
If the game crashed, report it before starting the game again a few times - only the newest 3 logs are included.


CREDITS
-------
Built on the ReXGlue SDK (BSD licence, portions derived from Xenia). Some game research from Saints Reborn by
Whompay (Apache 2.0). See THIRD_PARTY_NOTICES.md, LICENSE-ReXGlue.txt and the licenses folder.
Saints Row is (c) Deep Silver Volition / THQ / Plaion. This build contains no game data.
