# rex_setup.ps1 - builds and runs the Saints Row PC port on the ReXGlue SDK.
#
# Builds the ReXGlue SDK with our patches (rex\sdk-patches) and flags (only when they change), generates the game's
# C++ from your default.xex, builds the project in .\rex, makes the keyboard button pictures and starts the game.
#
# Usage (from the SR-PC-Kit folder):
#   .\rex_setup.ps1                 SDK (first time only) + project + build + run
#   .\rex_setup.ps1 -NoRun          stop after building
#   -Seconds <n>                    run time before the game is closed (default 300)
#   -Sdk <folder>                   SDK source folder (default ..\rex-sdk)
#   -Game <folder>                  extracted game (default ..\Saints Row (World) (En,Fr,De,Es,It))
# Needs: Visual Studio 2022 / Build Tools with "Desktop development with C++" + "C++ Clang Compiler for Windows"
# (the same as the Saints Reborn trial, which already built on this PC). Logs: rex_setup_log.txt, rex\run_log.txt.

param(
    [string]$Sdk  = (Join-Path (Split-Path -Parent $PSScriptRoot) "rex-sdk"),
    [string]$Game = (Join-Path (Split-Path -Parent $PSScriptRoot) "Saints Row (World) (En,Fr,De,Es,It)"),
    [string]$SdkCommit = "c94f5ebdcb3c9d1a460ca48e04f9758448f8d518",   # ReXGlue SDK v0.10.0 - builds with VS2022 clang
    [int]$Seconds = 300,
    [string[]]$GameArgs = @(),   # extra game options, e.g. --depth_float24_convert_in_pixel_shader=false
    [switch]$NoRun
)
$ErrorActionPreference = "Continue"
$Kit = $PSScriptRoot
$Proj = Join-Path $Kit "rex"
$SdkInstall = Join-Path $Sdk "out\install\win-amd64"
Start-Transcript -Path (Join-Path $Kit "rex_setup_log.txt") -Force | Out-Null
function Say($t) { Write-Host "`n== $t ==" -ForegroundColor Cyan }
function Stop-Here($t) { Write-Host "`nSTOPPED: $t" -ForegroundColor Red; Stop-Transcript | Out-Null; exit 1 }
function Must($exe, [string[]]$a) { & $exe @a; if ($LASTEXITCODE -ne 0) { Stop-Here "'$exe $($a -join ' ')' failed (exit $LASTEXITCODE)" } }

# ---- 1. compiler environment (Visual Studio x64 + its clang) ----
Say "1/5 Loading the Visual Studio build environment"
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { Stop-Here "Visual Studio Installer not found" }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Llvm.Clang Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
if (-not $vs) { Stop-Here "No Visual Studio with 'C++ Clang Compiler for Windows' + 'MSVC x64 build tools' found" }
# Run vcvars64 and copy its environment. Its own messages go to a log so a failure is visible instead of silent
# (2026-12-02: a build failed with "'cstring' file not found" = the C++ standard headers were not on INCLUDE).
# Start from a clean environment: this script sets the VS variables in the PowerShell window it runs in, so every run
# in the same window used to add to PATH again until vcvars failed with "The input line is too long" (2026-12-02).
$env:PATH = ([Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [Environment]::GetEnvironmentVariable("Path", "User")).TrimEnd(';')
foreach ($n in "INCLUDE", "LIB", "LIBPATH", "EXTERNAL_INCLUDE", "VSINSTALLDIR", "VCINSTALLDIR", "VCToolsInstallDir", "DevEnvDir", "__VSCMD_PREINIT_PATH") {
    Remove-Item "env:$n" -ErrorAction SilentlyContinue
}
Get-ChildItem env: | Where-Object { $_.Name -like "VSCMD_*" -or $_.Name -like "__VSCMD*" } | ForEach-Object { Remove-Item "env:$($_.Name)" }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$vcLog = Join-Path $Kit "rex_vcvars_log.txt"
$marker = "=====ENV====="
$out = cmd /c "`"$vcvars`" > `"$vcLog`" 2>&1 && echo $marker && set"
$seen = $false
foreach ($line in $out) {
    if ($line.Trim() -eq $marker) { $seen = $true; continue }
    if ($seen -and $line -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] }
}
$stlOk = $false
foreach ($d in ($env:INCLUDE -split ';')) { if ($d -and (Test-Path (Join-Path $d "cstring"))) { $stlOk = $true; break } }
if (-not $seen -or -not $stlOk) {
    Get-Content $vcLog -ErrorAction SilentlyContinue | Select-Object -Last 15 | ForEach-Object { Write-Host "  vcvars: $_" }
    Write-Host "  INCLUDE = $env:INCLUDE"
    Stop-Here ("The Visual Studio C++ environment did not load (C++ standard headers not found). Open the Visual Studio " +
        "Installer: if an update or 'Repair' is pending, finish it (and restart the PC if asked), then run this again.")
}
$env:PATH = (Join-Path $vs "VC\Tools\Llvm\x64\bin") + ";" + $env:PATH
# A build folder configured with a different Visual Studio's clang (e.g. VS 18 before its C++ headers went missing,
# 2026-12-02) keeps using that compiler: forget the configuration so CMake picks up the one we just loaded.
# Ninja: the build folders remember where ninja.exe was when they were first configured. If that copy has gone (for
# example winget updated or removed it), configuring fails with "no such file or directory" - so always pass the
# ninja.exe found now.
$ninja = (Get-Command ninja -ErrorAction SilentlyContinue | Select-Object -First 1).Source
if (-not $ninja) {
    $vsNinja = Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    if (Test-Path $vsNinja) { $ninja = $vsNinja }
}
if (-not $ninja) { Stop-Here "Ninja not found - install it with:  winget install Ninja-build.Ninja  (then open a new window)" }
$makeProgram = "-DCMAKE_MAKE_PROGRAM=$($ninja.Replace('\', '/'))"

function Reset-IfOtherCompiler($buildDir) {
    $cache = Join-Path $buildDir "CMakeCache.txt"
    if (-not (Test-Path $cache)) { return }
    # The full path CMake resolved (the cache itself may only say "clang++").
    $info = Get-ChildItem (Join-Path $buildDir "CMakeFiles") -Recurse -Filter "CMakeCXXCompiler.cmake" -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $info) { return }
    $cc = Select-String -Path $info.FullName -Pattern '^set\(CMAKE_CXX_COMPILER "(.*)"\)' | Select-Object -First 1
    if (-not $cc) { return }
    $used = $cc.Matches[0].Groups[1].Value.Replace('/', '\')
    if (-not ($used -like ($vs + '*'))) {
        Write-Host "$buildDir was configured with another compiler ($used) - reconfiguring"
        Remove-Item $cache -Force
        Remove-Item (Join-Path $buildDir "CMakeFiles") -Recurse -Force -ErrorAction SilentlyContinue
    }
}
Reset-IfOtherCompiler (Join-Path $Kit "rex\out\build\win-amd64-release")
foreach ($t in "git", "clang", "clang++", "cmake", "ninja") { if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { Stop-Here "'$t' not found" } }
Write-Host "Visual Studio: $vs"
if (-not (Test-Path (Join-Path $Game "default.xex"))) { Stop-Here "default.xex not found in '$Game' (use -Game)" }

# ---- 2. stock SDK (once) ----
# Our own SDK changes: rex\sdk-patches\*.patch, applied in name order on a clean checkout. Changing a patch changes
# the stamp, so the SDK is rebuilt (incrementally - only the touched files recompile).
$patches = @(Get-ChildItem (Join-Path $Kit "rex\sdk-patches") -Filter "*.patch" -ErrorAction SilentlyContinue | Sort-Object Name)
$patchKey = ($patches | ForEach-Object { (Get-FileHash $_.FullName -Algorithm SHA1).Hash.Substring(0, 8) }) -join "-"
# R63b: our compiler flags for the SDK (its preset: -march=x86-64-v2). x86-64-v3 = AVX2 / FMA / BMI like the game code,
# -ffp-contract=off keeps float results as before (no FMA contraction), -g -gcodeview = debug symbols (PDB files, no
# speed cost) so our profiler can name the SDK functions the GPU command thread spends its time in. A change here
# changes the stamp, so the SDK is rebuilt (all of it).
$SdkFlags = "-march=x86-64-v3 -ffp-contract=off -g -gcodeview"
$flagsKey = (Get-FileHash -InputStream ([IO.MemoryStream]::new([Text.Encoding]::UTF8.GetBytes($SdkFlags))) -Algorithm SHA1).Hash.Substring(0, 8)
$stamp = Join-Path $Sdk ".built-$SdkCommit-$patchKey-f$flagsKey"
if (-not (Test-Path $stamp)) {
    Say "2/5 Building the ReXGlue SDK ($($SdkCommit.Substring(0,7)), our patches and flags) - only when they change, 15-40 minutes"
    if (-not (Test-Path (Join-Path $Sdk ".git"))) { Must "git" @("clone", "https://github.com/rexglue/rexglue-sdk.git", $Sdk) }
    Push-Location $Sdk
    Must "git" @("-c", "advice.detachedHead=false", "checkout", "--force", $SdkCommit)
    & git submodule update --init --recursive --force --depth 1
    if ($LASTEXITCODE -ne 0) { Must "git" @("submodule", "update", "--init", "--recursive", "--force") }
    foreach ($pt in $patches) {
        Write-Host "Applying our SDK patch $($pt.Name)"
        # Git on Windows may check the .patch out with CRLF line endings; the SDK sources are LF. Apply an LF copy.
        $lf = Join-Path $env:TEMP $pt.Name
        [IO.File]::WriteAllText($lf, ([IO.File]::ReadAllText($pt.FullName) -replace "`r`n", "`n"))
        Must "git" @("apply", "--whitespace=nowarn", "--ignore-whitespace", $lf)
    }
    Get-ChildItem $Sdk -Filter ".built-*" -Force | Remove-Item -Force
    # Windows git checks out libmspack's symlinks as tiny text files holding the link target: copy the real files.
    $ms = Join-Path $Sdk "thirdparty\libmspack\cabextract\mspack"
    if (Test-Path $ms) {
        Get-ChildItem $ms -File | Where-Object { $_.Length -lt 300 } | ForEach-Object {
            $rel = (Get-Content -Raw $_.FullName).Trim()
            if ($rel -match '^(\.\./)+[\w./\\-]+$') { $src = [IO.Path]::GetFullPath((Join-Path $_.DirectoryName $rel)); if (Test-Path $src) { Copy-Item -Force $src $_.FullName } }
        }
    }
    Reset-IfOtherCompiler (Join-Path $Sdk "out\build\win-amd64")
    Must "cmake" @("--preset", "win-amd64", $makeProgram, "-DCMAKE_C_FLAGS=$SdkFlags", "-DCMAKE_CXX_FLAGS=$SdkFlags")
    $sdkLog = Join-Path $Kit "rex_sdk_build_log.txt"
    & cmake --build out/build/win-amd64 --target install --config Release 2>&1 | Tee-Object -FilePath $sdkLog
    if ($LASTEXITCODE -ne 0) { Stop-Here "SDK build failed - the errors are in rex_sdk_build_log.txt" }
    Pop-Location
    New-Item -ItemType File -Force $stamp | Out-Null
} else { Say "2/5 ReXGlue SDK already built - skipped" }
$rexglue = Join-Path $SdkInstall "bin\rexglue.exe"
if (-not (Test-Path $rexglue)) { Stop-Here "rexglue.exe not found at $rexglue" }
$env:CMAKE_PREFIX_PATH = $SdkInstall

# ---- 3. our project (once) ----
# Clean up a first attempt that wrote the project into the kit folder itself (v0.10 "init" writes into --project-root).
$stray = Join-Path $Kit "saintsrow_manifest.toml"
if ((Test-Path $stray) -and ((Get-Content -Raw $stray) -match "Generated by ReXGlue")) {
    Say "Removing the project files a first attempt put in the kit folder"
    foreach ($f in "CMakeLists.txt", "CMakePresets.json", "saintsrow_manifest.toml", "src", "generated", "rex_init_tmp") {
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue (Join-Path $Kit $f)
    }
}
if (-not (Test-Path (Join-Path $Proj "CMakePresets.json"))) {
    Say "3/5 Creating our ReXGlue project in .\rex"
    $assets = Join-Path $Proj "assets"            # the xex stays here (manifest points to it); not in git
    New-Item -ItemType Directory -Force $assets | Out-Null
    Copy-Item -Force (Join-Path $Game "default.xex") $assets
    Push-Location $Proj
    Must $rexglue @("init", "--project-name", "saintsrow", "--xex-path", "assets/default.xex", "--project-root", ".")
    Pop-Location
} else { Say "3/5 Project .\rex already exists - skipped" }

# Per-thread guest interrupt locks (R51; idea: Saints Reborn by Whompay, Apache 2.0 - see THIRD_PARTY_NOTICES.md).
# The generated header's REX_ENTER/LEAVE_GLOBAL_LOCK took ONE process-wide mutex whenever recompiled code turns
# "interrupts off", and REX_CHECK_GLOBAL_LOCK (every mfmsr) locked and unlocked it too - 112 game functions, the job
# system among them, contending across all game threads. On the Xbox 360 "interrupts off" only keeps the current
# hardware thread from being preempted; the regions wrap lwarx/stwcx. updates, which are real compare-and-swaps here.
# So only a per-thread depth is kept. Environment variable REX_GUEST_GLOBAL_LOCK=1 brings the shared mutex back.
# Codegen rewrites the header when it runs, so this is applied before the build and checked again after it.
function Set-PerThreadGuestLocks {
    $pch = Join-Path $Proj "generated\default\saintsrow_pch.h"
    if (-not (Test-Path $pch)) { return $false }
    $text = [IO.File]::ReadAllText($pch)
    if ($text.Contains("ppc_guest_lock_depth_")) { return $false }
    $start = $text.IndexOf("inline std::atomic<i32>& ppc_global_lock_count_()")
    if ($start -lt 0) { Write-Host "Guest lock change: header pattern not found - skipped" -ForegroundColor Yellow; return $false }
    $unlock = $text.IndexOf("global_critical_region::mutex().unlock();", $start)
    $end = if ($unlock -ge 0) { $text.IndexOf("} while (0)", $unlock) } else { -1 }
    if ($end -lt 0) { Write-Host "Guest lock change: header pattern not found - skipped" -ForegroundColor Yellow; return $false }
    $end += "} while (0)".Length
    $new = @"
// Saints Row port (rex_setup.ps1): per-thread guest interrupt locks - see the comment there.
#include <cstdlib>
inline i32& ppc_guest_lock_depth_() {
  thread_local i32 depth = 0;
  return depth;
}
inline const bool ppc_guest_global_lock_ = [] {
  const char* v = std::getenv("REX_GUEST_GLOBAL_LOCK");
  return v != nullptr && v[0] == '1';
}();

#define REX_CHECK_GLOBAL_LOCK() (u64(ppc_guest_lock_depth_() ? 0 : 0x8000))

#define REX_ENTER_GLOBAL_LOCK()                                                     \
  do {                                                                              \
    if (ppc_guest_global_lock_) rex::thread::global_critical_region::mutex().lock(); \
    ++ppc_guest_lock_depth_();                                                      \
  } while (0)

#define REX_LEAVE_GLOBAL_LOCK()                                                       \
  do {                                                                                \
    --ppc_guest_lock_depth_();                                                        \
    if (ppc_guest_global_lock_) rex::thread::global_critical_region::mutex().unlock(); \
  } while (0)
"@
    [IO.File]::WriteAllText($pch, $text.Substring(0, $start) + $new + $text.Substring($end))
    Write-Host "Guest interrupt locks: per thread (generated header updated - every game source recompiles once)"
    return $true
}

# ---- the game's own icon for saintsrow.exe (taken from default.xex, never committed) ----
$icon = Join-Path $Proj "out\icon\saintsrow.ico"
if (-not (Test-Path $icon)) {
    try { & (Join-Path $Kit "tools\game_icon.ps1") -Xex (Join-Path $Game "default.xex") -Out $icon }
    catch { Write-Host "Game icon not made ($($_.Exception.Message)) - the exe gets no icon" -ForegroundColor Yellow }
}

# ---- 4. codegen + build ----
Say "4/5 Recompiling and building (the first time compiles ~34,000 functions: 15-60 minutes)"
Push-Location $Proj
# The project's CMake only adds the recompiled sources if generated\default\sources.cmake exists when it
# configures, and codegen writes that file during the build. So after the first codegen, configure again.
$sourcesList = Join-Path $Proj "generated\default\sources.cmake"
$hadSources = Test-Path $sourcesList
Set-PerThreadGuestLocks | Out-Null
Must "cmake" @("--preset", "win-amd64-release", $makeProgram)
& cmake --build --preset win-amd64-release 2>&1 | Tee-Object -FilePath (Join-Path $Kit "rex_build_log.txt")
$buildCode = $LASTEXITCODE
if (-not $hadSources -and (Test-Path $sourcesList)) {
    Write-Host "Codegen ran for the first time - configuring again to add the recompiled code, then building."
    Must "cmake" @("--preset", "win-amd64-release", $makeProgram)
    & cmake --build --preset win-amd64-release 2>&1 | Tee-Object -FilePath (Join-Path $Kit "rex_build_log.txt")
    $buildCode = $LASTEXITCODE
}
if ($buildCode -eq 0 -and (Set-PerThreadGuestLocks)) {    # codegen ran during the build and rewrote the header
    & cmake --build --preset win-amd64-release 2>&1 | Tee-Object -FilePath (Join-Path $Kit "rex_build_log.txt")
    $buildCode = $LASTEXITCODE
}
Pop-Location
if ($buildCode -ne 0) { Stop-Here "build failed - the errors are in rex_build_log.txt" }
$exe = Get-ChildItem -Recurse (Join-Path $Proj "out\build\win-amd64-release") -Filter "saintsrow.exe" | Select-Object -First 1
if (-not $exe) { Stop-Here "saintsrow.exe not found after the build" }
# The GPU plugin (rexgpu-xenos.dll) isn't copied by the build - only rexruntime.dll is.
foreach ($dll in Get-ChildItem (Join-Path $SdkInstall "bin") -Filter "*.dll") { Copy-Item -Force $dll.FullName $exe.DirectoryName }
# Settings (resolution, fullscreen, ...): saintsrow.toml next to the exe, read by the SDK at start-up. Created from our
# defaults the first time only - the player's own changes (or the F4 overlay's) are never overwritten.
$settings = Join-Path $exe.DirectoryName "saintsrow.toml"
if (-not (Test-Path $settings)) {
    Copy-Item (Join-Path $Proj "saintsrow.default.toml") $settings
    Write-Host "Settings file created: $settings"
} else { Write-Host "Settings: $settings" }
# Keyboard / mouse button prompts (R61): tools\kbm_glyphs reads the button textures from the player's own packfiles
# and makes kbm_glyphs.bin next to the exe (it holds parts of the game's textures, so it is never committed). Made
# again when the tool changes. Without it the game just shows the controller's buttons.
$glyphSrc = Join-Path $Kit "tools\kbm_glyphs\kbm_glyphs.cpp"
$glyphBin = Join-Path $exe.DirectoryName "kbm_glyphs.bin"
if ((Test-Path $glyphSrc) -and (-not (Test-Path $glyphBin) -or (Get-Item $glyphSrc).LastWriteTime -gt (Get-Item $glyphBin).LastWriteTime)) {
    $glyphDir = Join-Path $Proj "out\kbm_glyphs"
    New-Item -ItemType Directory -Force $glyphDir | Out-Null
    $glyphExe = Join-Path $glyphDir "kbm_glyphs.exe"
    $glyphLog = Join-Path $Kit "kbm_glyphs_log.txt"
    & cl /nologo /O2 /EHsc /std:c++20 "/I$(Join-Path $Sdk 'thirdparty\stb')" $glyphSrc "/Fe$glyphExe" "/Fo$glyphDir\" 2>&1 | Out-File $glyphLog
    if ($LASTEXITCODE -eq 0) { & $glyphExe (Join-Path $Game "packfiles") $glyphBin 2>&1 | Out-File -Append $glyphLog }
    if ($LASTEXITCODE -eq 0 -and (Test-Path $glyphBin)) { Write-Host "Keyboard button prompts made: $glyphBin" }
    else { Write-Host "Keyboard button prompts not made (controller buttons stay) - see kbm_glyphs_log.txt" -ForegroundColor Yellow }
}
Write-Host "Built: $($exe.FullName)"

# ---- 5. run ----
if ($NoRun) { Stop-Transcript | Out-Null; exit 0 }
Say "5/5 Running for $Seconds s (close the window to stop early)"
$p = Start-Process -FilePath $exe.FullName -ArgumentList (@("--game_data_root=`"$Game`"") + $GameArgs) -WorkingDirectory $exe.DirectoryName `
     -RedirectStandardOutput (Join-Path $Proj "run_log.txt") -RedirectStandardError (Join-Path $Proj "run_err.txt") -PassThru
if (-not $p.WaitForExit($Seconds * 1000)) { Stop-Process -Id $p.Id -Force; Write-Host "Closed after $Seconds s." }
else { Write-Host "Exited by itself, exit code $($p.ExitCode)" }
Write-Host "Logs: $(Join-Path $exe.DirectoryName 'logs')"
Stop-Transcript | Out-Null
