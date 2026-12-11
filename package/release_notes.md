## Saints Row PC - test build {VERSION}

A native Windows version of Saints Row (Xbox 360), made by recompiling the game. **Test build: expect bugs, and please report them.**

**You need your own copy of the Xbox 360 game** (a disc image `.iso`, or the extracted game folder with `default.xex`). No game files are included.

### Quick start
1. Download **{ZIP}** below and unzip it (right-click > Extract All). Put it somewhere with about 8 GB free.
2. Double-click **Play.bat**. If Windows says "Windows protected your PC", click **More info** > **Run anyway**.
3. The first time, pick your game's `.iso` or `default.xex`. It's remembered from then on.
4. Say Yes to the Desktop shortcut.

Full instructions, controls and settings are in `README.txt` inside the zip.

### Needs
- Windows 10 or 11 (64-bit), a DirectX 12 graphics card
- A processor with AVX2 (Intel 4th generation / AMD Ryzen or newer)

### What's in this build
- Keyboard and mouse controls (Saints Reborn's layout) with keyboard button prompts in game
- Frame rate unlocked (limit in OPTIONS > DISPLAY), smoother frame pacing, faster GPU command handling
- Aspect ratio (Auto from your monitor, up to 32:9), internal resolution up to 4K, shadow quality, depth of field
- Lights, flares and car lights correctly hidden behind buildings

### Known issues
- On screens that aren't 16:9 the HUD is stretched
- A short hitch can happen the first time an area or effect is seen
- Frame rate dips a bit in busy downtown areas and when driving fast

### Reporting a problem
Double-click **Report a problem.bat** in the game folder, describe what happened, and attach the zip it puts on your Desktop to a [new issue](https://github.com/Lewis-Allen-2001/Saints-Row-Recomp/issues/new?template=bug_report.md).
