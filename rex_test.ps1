# rex_test.ps1 - one command for the ReXGlue port: pull from GitHub, build, run, summarise the log.
#   .\rex_test.ps1                 run for 600 s (close the window earlier to stop)
#   .\rex_test.ps1 -Seconds 300
# Summary: rex_test_summary.txt (in the kit folder). Full game log: rex\out\build\win-amd64-release\logs\.
param([int]$Seconds = 600, [string[]]$GameArgs = @(), [switch]$Stock)   # -GameArgs '--name=value','--other=value'
$Kit = $PSScriptRoot
Set-Location $Kit
Write-Host "== Pulling from GitHub ==" -ForegroundColor Cyan
git pull --ff-only
if ($LASTEXITCODE -ne 0) { Write-Host "git pull failed - fix that first (local changes?)" -ForegroundColor Red; exit 1 }

# -Stock: all of our rendering changes off (A/B against the plain SDK): single-pass rendering, white null textures,
# the 7e3 clamp, exact float24 depth, bigger shadow map. (Keyboard / mouse and the video-mode pin stay.)
if ($Stock) {
    $GameArgs += @("--single_pass_rendering=false", "--null_textures_white=false", "--rtv_clamp_7e3=false",
                   "--depth_float24_convert_in_pixel_shader=false", "--depth_float24_round=false", "--shadow_map_size=960")
}
& (Join-Path $Kit "rex_setup.ps1") -Seconds $Seconds -GameArgs $GameArgs
$code = $LASTEXITCODE

# ---- summary of the newest game log ----
$logDir = Join-Path $Kit "rex\out\build\win-amd64-release\logs"
$log = Get-ChildItem $logDir -Filter "*.log" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime | Select-Object -Last 1
$out = Join-Path $Kit "rex_test_summary.txt"
$lines = @("ReXGlue port test - $(Get-Date -Format 'yyyy-MM-dd HH:mm')", "Build/run script exit code: $code")
if ($log) {
    $all = Get-Content $log.FullName
    $lines += "Game log: $($log.Name), $($all.Count) lines"
    $lines += "", "Warnings / errors (grouped, most frequent first):"
    $lines += $all | Where-Object { $_ -match '\] \[(warning|error|critical)\] ' } |
        ForEach-Object { $m = $_ -replace '^\[[^\]]*\] ', '' -replace '\[t\d+\] ', '' -replace '0x[0-9A-Fa-f]+', '0x?' -replace '\d+', 'N'; $m.Substring(0, [Math]::Min(160, $m.Length)) } |
        Group-Object | Sort-Object Count -Descending | Select-Object -First 40 | ForEach-Object { "{0,7}  {1}" -f $_.Count, $_.Name }
    $lines += "", "Last 15 lines:"
    $lines += $all | Select-Object -Last 15
} else { $lines += "No game log found in $logDir" }
$lines | Set-Content $out
Write-Host "`nSummary written to rex_test_summary.txt" -ForegroundColor Green
