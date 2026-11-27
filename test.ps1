# One-step test: build, run the game hands-free, and write a short summary.
#   .\test.ps1                  build + 90 s run, pressing A at 10 and 14 s (reaches Player Creation)
#   .\test.ps1 -NoBuild         run again without building
#   .\test.ps1 -NoPull          don't fetch Claude's latest changes from GitHub first
#   .\test.ps1 -Seconds 90 -Press "10,14,45Y"    (A by default; add Y/B/X/S for another button; -Press none = none)
#   .\test.ps1 -NoBuild -Extra "--no-workarounds"   pass extra options to the game
#   .\test.ps1 -ShaderCheck      translate + compile every captured shader instead of running the game
# The summary goes to test_summary.txt (and the full log stays in runtime\build\saintsrow_log.txt).
param(
  [int]$Seconds = 90,
  [string]$Press = "10,14",
  [switch]$NoBuild,
  [switch]$NoPull,
  [string]$Extra = "",
  [switch]$ShaderCheck
)
try {
Set-Location $PSScriptRoot
$ErrorActionPreference = "Continue"

if (-not $NoPull -and (Test-Path .git)) {
  Write-Host "== Getting the latest changes from GitHub" -ForegroundColor Cyan
  $before = git rev-parse HEAD:test.ps1
  git pull --ff-only
  if ($LASTEXITCODE) { Write-Host "git pull failed (see above). Tell Claude 'done', or run again with -NoPull." -ForegroundColor Red; exit 1 }
  if ((git rev-parse HEAD:test.ps1) -ne $before) {
    # this script itself was updated: run the new version so new options work this time
    Write-Host "== test.ps1 was updated - restarting it" -ForegroundColor Cyan
    & $PSCommandPath @PSBoundParameters @args -NoPull   # @args: options the old version did not know yet
    exit $LASTEXITCODE
  }
}

if (-not $NoBuild) {
  Write-Host "== Building" -ForegroundColor Cyan
  & "$PSScriptRoot\build_exe.ps1" *>&1 | Tee-Object build_log.txt
  if ($LASTEXITCODE) { Write-Host "Build failed: not running the game. Tell Claude 'done'." -ForegroundColor Red; exit 1 }
}

if ($ShaderCheck) {
  Write-Host "== Translating and compiling every captured shader" -ForegroundColor Cyan
  $p = Start-Process -FilePath "$PSScriptRoot\runtime\build\SaintsRowPC.exe" -WorkingDirectory "$PSScriptRoot\runtime\build" -ArgumentList @("--shader-check") -PassThru
  if (-not $p.WaitForExit(900 * 1000)) { Stop-Process -Id $p.Id -Force }
  $log = Get-Content "runtime\build\saintsrow_log.txt"
  $out = New-Object System.Collections.Generic.List[string]
  $out.Add("Saints Row shader check - $(Get-Date -Format 'yyyy-MM-dd HH:mm')")
  $out.Add("")
  $res = $log | Select-String '>> shader check: .*' | Select-Object -Last 1
  $out.Add("Result:   $(if ($res) { $res.Line.Trim() } else { 'no result (the check did not finish)' })")
  $out.Add("")
  $feat = $log | Select-String '>> shader features: .*' | Select-Object -Last 1
  if ($feat) { $out.Add("Features: $($feat.Line.Trim())") }
  $log | Select-String '>> shader .* (uses memexport|samples textures)' | ForEach-Object { $out.Add("  " + $_.Line.Trim()) }
  $retry = $log | Select-String '>> shader check retries.*' | Select-Object -Last 1
  if ($retry) { $out.Add("Retries:  $($retry.Line.Trim())") }
  $out.Add("")
  $log | Select-String '^!! shader ' | ForEach-Object { $out.Add("  " + $_.Line.Trim()) }
  $out.Add("")
  if ($log | Select-String '^!! shader ') { $out.Add("(failed shaders: runtime\build\shaders_hlsl - HLSL and compiler error for each)") }
  else { $out.Add("All shaders compiled - nothing to fix.") }
  $out | Set-Content test_summary.txt
  $out | ForEach-Object { Write-Host $_ }
  Write-Host "`nSummary saved to test_summary.txt - tell Claude 'done'." -ForegroundColor Green
  exit 0
}

Write-Host "== Running the game for $Seconds s (buttons pressed at $Press s). Keep your hands off the keyboard." -ForegroundColor Cyan
Set-Location "$PSScriptRoot\runtime\build"
$t = Get-Date
$p = Start-Process -FilePath "$PSScriptRoot\runtime\build\SaintsRowPC.exe" -WorkingDirectory "$PSScriptRoot\runtime\build" -ArgumentList (@("--skip-videos","--autotest",$Seconds) + $(if ($Press -ne "none") { @("--press",$Press) } else { @() }) + ($Extra -split ' ' | Where-Object { $_ })) -PassThru
# safety net: the exe stops itself, but don't wait forever if it hangs on the way out
if (-not $p.WaitForExit(($Seconds + 30) * 1000)) { Stop-Process -Id $p.Id -Force; $code = "killed (did not stop by itself)" }
else { $code = $p.ExitCode }
$secs = [int]((Get-Date) - $t).TotalSeconds
Add-Content saintsrow_log.txt "-- exe ended after $secs s with exit code $code"
Set-Location $PSScriptRoot

# ---- summary ----
$log = Get-Content "runtime\build\saintsrow_log.txt"
$out = New-Object System.Collections.Generic.List[string]
$out.Add("Saints Row test run - $(Get-Date -Format 'yyyy-MM-dd HH:mm')$(if ($Extra) { "  (options: $Extra)" })")
$out.Add("")
if ($log -match '^-- autotest finished') { $result = "OK: still running after $Seconds s (no crash)" }
elseif ($log -match '^!! CRASH') { $result = "CRASHED" }
elseif ($log -match 'KeBugCheck') { $result = "GAME STOPPED ITSELF (KeBugCheck)" }
elseif ($log -match '^game asked to exit') { $result = "GAME EXITED" }
else { $result = "ENDED UNEXPECTEDLY" }
$out.Add("Result:   $result  (ran $secs s, exit code $code)")

$frames = ($log | Select-String '>> VdSwap: game presented frame (\d+)' | Select-Object -Last 1)
$gpu = ($log | Select-String '>> GPU: .*' | Select-Object -Last 1)
$shaders = ($log | Select-String '>> shaders: .*' | Select-Object -Last 1)
$out.Add("Frames:   $(if ($frames) { $frames.Matches[0].Groups[1].Value } else { 'none' })")
$out.Add("GPU:      $(if ($gpu) { $gpu.Line.Trim() } else { 'no activity' })")
$out.Add("Shaders:  $(if ($shaders) { $shaders.Line.Trim() } else { 'none captured' })  (saved in runtime\build\shaders)")
$files = $log | Select-String 'open "([^"]+)"' | ForEach-Object { $_.Matches[0].Groups[1].Value } | Select-Object -Last 3
$out.Add("Last files opened: $($files -join ', ')")
$extraObjs = ($log | Select-String 'handing out extra object').Count
$out.Add("Workaround: extra command-buffer objects handed out: $extraObjs (logged up to 20)")
$presses = ($log | Select-String 'autotest: pressing').Count
$out.Add("Auto button presses delivered to the game: $presses")
$out.Add("")

$errs = $log | Where-Object { $_ -like '!!*' -and $_ -notlike '*0xE06D7363*' } | Select-Object -Unique
$out.Add("Errors ($($errs.Count) different):")
$errs | Select-Object -First 25 | ForEach-Object { $out.Add("  $_") }
$out.Add("")

# what every thread was doing at the last health check
$w = ($log | Select-String '^-- watchdog' | Select-Object -Last 1)
if ($w) {
  $out.Add("Threads at the last health check:")
  for ($i = $w.LineNumber - 1; $i -lt $log.Count; $i++) {
    $l = $log[$i]
    if ($i -gt $w.LineNumber - 1 -and $l -notlike '--*') { break }
    if ($l -like '-- constant upload*' -or $l -like '-- GPU progress*') { continue }
    $out.Add("  $l")
  }
}
$out | Set-Content test_summary.txt
$out | ForEach-Object { Write-Host $_ }
Write-Host "`nSummary saved to test_summary.txt - tell Claude 'done'." -ForegroundColor Green
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
