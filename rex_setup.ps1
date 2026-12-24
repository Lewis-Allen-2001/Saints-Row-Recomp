# rex_setup.ps1 - builds and runs the Saints Row PC port on the ReXGlue SDK (v0.15.0).
#
# Builds the ReXGlue SDK with our patches (rex\sdk-patches) and flags (only when they change), generates the game's
# C++ from your default.xex, builds the project in .\rex, makes the keyboard button pictures and starts the game.
#
# Usage (from the SR-PC-Kit folder):
#   .\rex_setup.ps1                 SDK (first time only) + project + build + run
#   .\rex_setup.ps1 -NoRun          stop after building
#   -Seconds <n>                    run time before the game is closed (default 300)
#   -Sdk <folder>                   SDK source folder (default ..\rex-sdk-0.15)
#   -Game <folder>                  extracted game (default ..\Saints Row (World) (En,Fr,De,Es,It))
#   -Clang <folder>                 the folder with clang++.exe, if it isn't found by itself
# Needs:
#   - Visual Studio 2022 or 2026, or its Build Tools, with "Desktop development with C++"
#   - Clang 22 or newer:  winget install --id LLVM.LLVM --exact --version 22.1.8
# Logs: rex_setup_log.txt, rex_sdk_build_log.txt, rex_build_log.txt, rex\run_log.txt.
#
# The version before this one (SDK v0.10, branch sdk-0.10) has its own folders: ..\rex-sdk, rex\out\build and
# rex\generated\default. So "git switch sdk-0.10" and "git switch main" each go back to a finished build.

param(
    [string]$Sdk  = (Join-Path (Split-Path -Parent $PSScriptRoot) "rex-sdk-0.15"),
    [string]$Game = (Join-Path (Split-Path -Parent $PSScriptRoot) "Saints Row (World) (En,Fr,De,Es,It)"),
    [string]$SdkCommit = "0a5135fadf3befbf7782a7417cef68c730c5b443",   # ReXGlue SDK v0.15.0
    [string]$Clang = "",
    [int]$Seconds = 300,
    [string[]]$GameArgs = @(),   # extra game options, e.g. --gpu.xenos.exact_write_invalidation=true
    [switch]$NoRun
)
$ErrorActionPreference = "Continue"
$Kit = $PSScriptRoot
$Proj = Join-Path $Kit "rex"
$SdkInstall = Join-Path $Sdk "out\install\win-amd64"
$BuildDir = Join-Path $Proj "out\build-v15\win-amd64-release"
Start-Transcript -Path (Join-Path $Kit "rex_setup_log.txt") -Force | Out-Null
function Say($t) { Write-Host "`n== $t ==" -ForegroundColor Cyan }
function Stop-Here($t) { Write-Host "`nSTOPPED: $t" -ForegroundColor Red; Stop-Transcript | Out-Null; exit 1 }
function Must($exe, [string[]]$a) { & $exe @a; if ($LASTEXITCODE -ne 0) { Stop-Here "'$exe $($a -join ' ')' failed (exit $LASTEXITCODE)" } }

# ---- 1. compiler environment (Visual Studio x64 libraries + Clang 22 or newer) ----
Say "1/5 Loading the Visual Studio build environment"
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { Stop-Here "Visual Studio Installer not found" }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
if (-not $vs) { Stop-Here "No Visual Studio with the C++ build tools ('Desktop development with C++') found" }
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

# Clang: SDK v0.15 needs 22 or newer on Windows (its own releases are built with LLVM 22.1.8; 23 works too). VS 2022 has
# 19, so the LLVM installer's is looked at first, then Visual Studio's, then whatever is on the PATH.
function Get-ClangVersion([string]$dir) {
    $exe = Join-Path $dir "clang++.exe"
    if (-not (Test-Path -LiteralPath $exe)) { return $null }
    if ("$(& $exe --version)" -match 'version (\d+\.\d+\.\d+)') { return [version]$matches[1] }
    return $null
}
$places = @()
if ($Clang) { $places += $Clang }
if ($env:ProgramFiles) { $places += Join-Path $env:ProgramFiles "LLVM\bin" }
$places += Join-Path $vs "VC\Tools\Llvm\x64\bin"
$onPath = Get-Command clang++ -ErrorAction SilentlyContinue | Select-Object -First 1
if ($onPath) { $places += Split-Path -Parent $onPath.Source }
$clangDir = $null; $clangVersion = $null; $tooOld = @()
foreach ($place in $places) {
    $version = Get-ClangVersion $place
    if (-not $version) { continue }
    if ($version.Major -ge 22) { $clangDir = $place; $clangVersion = $version; break }
    $tooOld += "Clang $version in $place"
}
if (-not $clangDir) {
    foreach ($t in $tooOld) { Write-Host "  found $t - too old" -ForegroundColor Yellow }
    Stop-Here ("ReXGlue SDK v0.15 needs Clang 22 or newer. Install it with:`n" +
        "    winget install --id LLVM.LLVM --exact --version 22.1.8`n" +
        "then run this again. (It goes next to Visual Studio's own Clang and doesn't replace it.)")
}
$env:PATH = $clangDir + ";" + $env:PATH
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

# A build folder made with another Clang (another folder, or updated since) must not be mixed with this one: Clang 22
# changed how classes are laid out in calls. Returns true when the folder was made with another one.
function Test-OtherCompiler($folder) {
    if (-not (Test-Path (Join-Path $folder "CMakeCache.txt"))) { return $false }
    $info = Get-ChildItem (Join-Path $folder "CMakeFiles") -Recurse -Filter "CMakeCXXCompiler.cmake" -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $info) { return $true }
    $text = Get-Content -Raw $info.FullName
    $path = if ($text -match 'set\(CMAKE_CXX_COMPILER "(.*?)"\)') { $matches[1].Replace('/', '\') } else { "" }
    $version = if ($text -match 'set\(CMAKE_CXX_COMPILER_VERSION "(.*?)"\)') { $matches[1] } else { "" }
    if ($path -like "$clangDir\*" -and $version -eq "$clangVersion") { return $false }
    Write-Host "$folder was made with another compiler (Clang $version, $path) - building it again"
    return $true
}
if (Test-OtherCompiler $BuildDir) {   # settings, logs and button pictures in this folder stay
    Remove-Item (Join-Path $BuildDir "CMakeCache.txt") -Force
    Remove-Item (Join-Path $BuildDir "CMakeFiles") -Recurse -Force -ErrorAction SilentlyContinue
}
foreach ($t in "git", "clang", "clang++", "cmake", "ninja") { if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { Stop-Here "'$t' not found" } }
Write-Host "Visual Studio: $vs"
Write-Host "Clang: $clangVersion in $clangDir"
if (-not (Test-Path (Join-Path $Game "default.xex"))) { Stop-Here "default.xex not found in '$Game' (use -Game)" }

# ---- 2. the SDK (once) ----
# Our own SDK changes: rex\sdk-patches\*.patch, applied in name order on a clean checkout. Changing a patch changes
# the stamp, so the SDK is rebuilt (incrementally - only the touched files recompile).
$patches = @(Get-ChildItem (Join-Path $Kit "rex\sdk-patches") -Filter "*.patch" -ErrorAction SilentlyContinue | Sort-Object Name)
$patchKey = ($patches | ForEach-Object { (Get-FileHash $_.FullName -Algorithm SHA1).Hash.Substring(0, 8) }) -join "-"
# Our compiler flags for the SDK (its preset: -march=x86-64-v2). x86-64-v3 = AVX2 / BMI like the game code, -g
# -gcodeview = debug symbols (PDB files, no speed cost) so our profiler can name the SDK functions the GPU command
# thread spends its time in. The Tracy profiler hooks (one per draw and more) and the unit tests are left out. A
# change here changes the stamp, so the SDK is rebuilt (all of it).
$SdkFlags = "-march=x86-64-v3 -ffp-contract=off -g -gcodeview"
$SdkOptions = @("-DREXGLUE_ENABLE_TRACY=OFF", "-DREXGLUE_BUILD_TESTS=OFF")
$flagsKey = (Get-FileHash -InputStream ([IO.MemoryStream]::new([Text.Encoding]::UTF8.GetBytes("$SdkFlags $SdkOptions clang $clangVersion"))) -Algorithm SHA1).Hash.Substring(0, 8)
$stamp = Join-Path $Sdk ".built-$SdkCommit-$patchKey-f$flagsKey"
if (-not (Test-Path $stamp)) {
    Say "2/5 Building the ReXGlue SDK ($($SdkCommit.Substring(0,7)), our patches and flags) - only when they change, 15-40 minutes"
    if (-not (Test-Path (Join-Path $Sdk ".git"))) { Must "git" @("clone", "https://github.com/rexglue/rexglue-sdk.git", $Sdk) }
    Push-Location $Sdk
    & git cat-file -e "$SdkCommit^{commit}"
    if ($LASTEXITCODE -ne 0) { Must "git" @("fetch", "--tags", "origin") }
    Must "git" @("-c", "advice.detachedHead=false", "checkout", "--force", $SdkCommit)
    Must "git" @("clean", "-fdq", "--", "src", "include")  # the files our patches added last time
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
    $sdkBuild = Join-Path $Sdk "out\build\win-amd64"
    if (Test-OtherCompiler $sdkBuild) { Remove-Item $sdkBuild -Recurse -Force }
    Must "cmake" (@("--preset", "win-amd64", $makeProgram, "-DCMAKE_C_FLAGS=$SdkFlags", "-DCMAKE_CXX_FLAGS=$SdkFlags") + $SdkOptions)
    $sdkLog = Join-Path $Kit "rex_sdk_build_log.txt"
    & cmake --build out/build/win-amd64 --target install --config Release 2>&1 | Tee-Object -FilePath $sdkLog
    if ($LASTEXITCODE -ne 0) { Stop-Here "SDK build failed - the errors are in rex_sdk_build_log.txt" }
    Pop-Location
    New-Item -ItemType File -Force $stamp | Out-Null
} else { Say "2/5 ReXGlue SDK already built - skipped" }
$rexglue = Join-Path $SdkInstall "bin\rexglue.exe"
if (-not (Test-Path $rexglue)) { Stop-Here "rexglue.exe not found at $rexglue" }
$env:CMAKE_PREFIX_PATH = $SdkInstall

# ---- 3. the game's executable, which the code is generated from ----
$assets = Join-Path $Proj "assets"            # the xex stays here (the manifest points to it); not in git
$xex = Join-Path $assets "default.xex"
if (-not (Test-Path $xex)) {
    Say "3/5 Copying default.xex to rex\assets"
    New-Item -ItemType Directory -Force $assets | Out-Null
    Copy-Item -LiteralPath (Join-Path $Game "default.xex") $assets
} else { Say "3/5 default.xex is in rex\assets - skipped" }

# ---- the game's own icon for saintsrow.exe (taken from default.xex, never committed) ----
$icon = Join-Path $Proj "out\icon\saintsrow.ico"
if (-not (Test-Path $icon)) {
    try { & (Join-Path $Kit "tools\game_icon.ps1") -Xex (Join-Path $Game "default.xex") -Out $icon }
    catch { Write-Host "Game icon not made ($($_.Exception.Message)) - the exe gets no icon" -ForegroundColor Yellow }
}

# ---- 4. codegen + build ----
Say "4/5 Recompiling and building (the first time compiles ~22,000 functions: 10-60 minutes)"
# The build generates the game's code itself when default.xex, the manifest or the SDK changed (v0.15).
Push-Location $Proj
Must "cmake" @("--preset", "win-amd64-release", $makeProgram)
& cmake --build --preset win-amd64-release 2>&1 | Tee-Object -FilePath (Join-Path $Kit "rex_build_log.txt")
$buildCode = $LASTEXITCODE
Pop-Location
if ($buildCode -ne 0) { Stop-Here "build failed - the errors are in rex_build_log.txt" }
$exe = Get-Item (Join-Path $BuildDir "saintsrow.exe") -ErrorAction SilentlyContinue
if (-not $exe) { Stop-Here "saintsrow.exe not found after the build" }
# Settings (resolution, fullscreen, ...): saintsrow.toml next to the exe, read by the SDK at start-up. Created from our
# defaults the first time only - the player's own changes (or the F4 overlay's) are never overwritten.
$settings = Join-Path $exe.DirectoryName "saintsrow.toml"
if (-not (Test-Path $settings)) {
    Copy-Item (Join-Path $Proj "saintsrow.default.toml") $settings
    Write-Host "Settings file created: $settings"
} else { Write-Host "Settings: $settings" }
# The choices made in the game's menu: the first time, take them over from the SDK v0.10 build.
$options = Join-Path $exe.DirectoryName "saintsrow_options.txt"
$mainOptions = Join-Path $Proj "out\build\win-amd64-release\saintsrow_options.txt"
if (-not (Test-Path $options) -and (Test-Path $mainOptions)) {
    Copy-Item $mainOptions $options
    Write-Host "Menu choices taken over from the SDK v0.10 build"
}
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
# This build and the SDK v0.10 one use the same saves (Documents\saintsrow, same format). A copy from before the first start on
# the new SDK, once, in case something goes wrong with them.
$saves = Join-Path ([Environment]::GetFolderPath("MyDocuments")) "saintsrow"
$savesCopy = Join-Path $saves "saves before SDK v0.15"
if ((Test-Path -LiteralPath $saves) -and -not (Test-Path -LiteralPath $savesCopy)) {
    $folders = @(Get-ChildItem -LiteralPath $saves -Directory | Where-Object { $_.Name -match '^([0-9A-F]{8}|[0-9A-F]{16}|achievements)$' })
    if ($folders) {   # saved games, the game's own settings, achievements - not the shader cache
        New-Item -ItemType Directory $savesCopy | Out-Null
        foreach ($folder in $folders) { Copy-Item -LiteralPath $folder.FullName $savesCopy -Recurse }
        Write-Host "Copy of your saves made: $savesCopy"
    }
}

# ---- 5. run ----
if ($NoRun) { Stop-Transcript | Out-Null; exit 0 }
Say "5/5 Running for $Seconds s (close the window to stop early)"
$p = Start-Process -FilePath $exe.FullName -ArgumentList (@("--game_data_root=`"$Game`"") + $GameArgs) -WorkingDirectory $exe.DirectoryName `
     -RedirectStandardOutput (Join-Path $Proj "run_log.txt") -RedirectStandardError (Join-Path $Proj "run_err.txt") -PassThru
$null = $p.Handle   # without this, PowerShell doesn't know the exit code afterwards
if (-not $p.WaitForExit($Seconds * 1000)) { Stop-Process -Id $p.Id -Force; Write-Host "Closed after $Seconds s." }
else { Write-Host "Exited by itself, exit code $($p.ExitCode)" }
Write-Host "Logs: $(Join-Path $exe.DirectoryName 'logs')"
Stop-Transcript | Out-Null
