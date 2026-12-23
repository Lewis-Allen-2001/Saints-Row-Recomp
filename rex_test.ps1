# rex_test.ps1 - one command for the ReXGlue port: pull from GitHub, build, run, summarise the log.
#   .\rex_test.ps1                 run for 600 s (close the window earlier to stop)
#   .\rex_test.ps1 -Seconds 300
# Summary: rex_test_summary.txt (in the kit folder). Full game log: rex\out\build-v15\win-amd64-release\logs\.
param([int]$Seconds = 600, [string[]]$GameArgs = @(), [switch]$Stock)   # -GameArgs '--name=value','--other=value'
$Kit = $PSScriptRoot
Set-Location $Kit
Write-Host "== Pulling from GitHub ==" -ForegroundColor Cyan
git pull --ff-only
if ($LASTEXITCODE -ne 0) { Write-Host "git pull failed - fix that first (local changes?)" -ForegroundColor Red; exit 1 }

# -Stock: all of our rendering changes off (A/B against the plain SDK): single-pass rendering, white null textures,
# the 7e3 clamp, exact float24 depth, bigger shadow map. (Keyboard / mouse and the video-mode pin stay.)
if ($Stock) {
    $GameArgs += @("--saintsrow.single_pass_rendering=false", "--saintsrow.shadow_map_size=960",
                   "--gpu.d3d12.null_textures_white=false", "--gpu.d3d12.rtv_clamp_7e3=false",
                   "--gpu.xenos.depth_float24_convert_in_pixel_shader=false", "--gpu.xenos.depth_float24_round=false")
}
& (Join-Path $Kit "rex_setup.ps1") -Seconds $Seconds -GameArgs $GameArgs
$code = $LASTEXITCODE

# ---- summary of the newest game log ----
$logDir = Join-Path $Kit "rex\out\build-v15\win-amd64-release\logs"
$log = Get-ChildItem $logDir -Filter "*.log" -ErrorAction SilentlyContinue | Sort-Object LastWriteTime | Select-Object -Last 1
$out = Join-Path $Kit "rex_test_summary.txt"
$lines = @("ReXGlue port test - $(Get-Date -Format 'yyyy-MM-dd HH:mm')", "Branch $(git branch --show-current), commit $(git rev-parse --short HEAD)", "Build/run script exit code: $code")
if ($log) {
    $all = Get-Content $log.FullName
    $lines += "Game log: $($log.Name), $($all.Count) lines"
    $lines += "", "Warnings / errors (grouped, most frequent first):"
    # A line: date, time, level (W warning, E error, C critical), part of the SDK, thread, text.
    $lines += $all | Where-Object { $_ -cmatch '^\S+ \S+ [WEC] ' } |
        ForEach-Object { $m = $_ -replace '^\S+ \S+ ', '' -replace '\s+t\d+ ', ': ' -replace '0x[0-9A-Fa-f]+', '0x?' -replace '\d+', 'N'; $m.Substring(0, [Math]::Min(160, $m.Length)) } |
        Group-Object | Sort-Object Count -Descending | Select-Object -First 40 | ForEach-Object { "{0,7}  {1}" -f $_.Count, $_.Name }
    $lines += "", "Last 15 lines:"
    $lines += $all | Select-Object -Last 15
} else { $lines += "No game log found in $logDir" }
$lines | Set-Content $out
Write-Host "`nSummary written to rex_test_summary.txt" -ForegroundColor Green
