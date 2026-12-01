# ReXGlue trial - builds Saints Reborn (https://github.com/whompay/SaintsReborn, Apache License 2.0), which is a
# ReXGlue SDK project for this same game, in a separate folder next to this kit. Nothing in this kit is changed.
#
# Why Saints Reborn rather than a bare "rexglue init" project: the stock SDK needs fixes before Saints Row draws
# anything (nested indirect buffers execute nothing, waits on memory, frame flags for VdSwap...). Saints Reborn's
# setup applies exactly those (its SDK patch + game hooks) on the SDK version it pins (v0.10.0), so this shows what
# the ReXGlue approach achieves on this PC.
#
# Usage (from the SR-PC-Kit folder):   .\rexglue_trial.ps1
#   -Trial <folder>   where to build (default: ..\rexglue-trial)
#   -Game  <folder>   your extracted game (default: ..\Saints Row (World) (En,Fr,De,Es,It))
# Needs: Git, Visual Studio 2022 (or Build Tools) with "Desktop development with C++" + the individual components
# "C++ Clang Compiler for Windows" and "C++ CMake tools for Windows". About 15 GB of disk, 16 GB RAM, 30-90 minutes.

param(
    [string]$Trial = (Join-Path (Split-Path -Parent $PSScriptRoot) "rexglue-trial"),
    [string]$Game  = (Join-Path (Split-Path -Parent $PSScriptRoot) "Saints Row (World) (En,Fr,De,Es,It)")
)
$ErrorActionPreference = "Stop"
$log = Join-Path $PSScriptRoot "rexglue_trial_log.txt"
Start-Transcript -Path $log -Force | Out-Null
function Say($t) { Write-Host "`n== $t ==" -ForegroundColor Cyan }

try {
    Say "1/4 Checking the game files"
    if (-not (Test-Path (Join-Path $Game "default.xex"))) { throw "default.xex not found in '$Game' - pass -Game <folder with default.xex and packfiles>" }
    Write-Host "Game: $Game"

    Say "2/4 Getting Saints Reborn into $Trial"
    if (Test-Path (Join-Path $Trial ".git")) {
        git -C $Trial pull --ff-only
    } else {
        git clone --depth 1 https://github.com/whompay/SaintsReborn $Trial
    }
    if ($LASTEXITCODE -ne 0) { throw "git failed" }

    Say "3/4 Copying the game files to $Trial\dist\game (once, about 6 GB)"
    $dst = Join-Path $Trial "dist\game"
    if (-not (Test-Path (Join-Path $dst "default.xex"))) {
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        robocopy $Game $dst /E /NFL /NDL /NJH /NP | Out-Null
        if ($LASTEXITCODE -ge 8) { throw "copying the game files failed (robocopy $LASTEXITCODE)" }
    } else { Write-Host "Already there - skipped." }

    Say "4/4 Running Saints Reborn's setup (SDK download + patch + build, recompile, compile: 30-90 minutes)"
    & powershell -ExecutionPolicy Bypass -File (Join-Path $Trial "scripts\setup.ps1") -NoPause
    $code = $LASTEXITCODE
    if ($code -ne 0) { throw "setup failed (exit $code) - see $Trial\build\setup.log" }

    Say "Done"
    Write-Host "Play: $Trial\dist\saintsrow.exe   (or WhompaysModLoader.exe there)"
    Write-Host "Build log: $Trial\build\setup.log"
}
catch {
    Write-Host "`nTRIAL STOPPED: $_" -ForegroundColor Red
}
finally {
    Stop-Transcript | Out-Null
    Write-Host "This window's log: $log"
}
