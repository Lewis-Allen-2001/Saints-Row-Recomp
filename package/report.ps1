# report.ps1 - packs what's needed to look into a problem into one zip on your Desktop ("Report a problem.bat").
# It holds: your description, the newest game logs, the settings files and basic PC details (Windows, processor,
# memory, graphics card and driver). No game files and nothing else from your PC.
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
Add-Type -AssemblyName System.Windows.Forms
$stamp = Get-Date -Format "yyyyMMdd-HHmm"
$work = Join-Path $env:TEMP "SaintsRow-report-$stamp"
if (Test-Path $work) { Remove-Item $work -Recurse -Force }
New-Item -ItemType Directory -Force $work | Out-Null

# ---- your description ----
$problem = Join-Path $work "problem.txt"
@"
Please describe the problem, then save this file (Ctrl+S) and close Notepad.

What happened:


What you were doing just before (mission / place / menu, on foot or driving, keyboard or controller):


Does it happen every time? If so, how to make it happen:


Anything else (screenshot / video link, time it happened):

"@ | Set-Content -Path $problem -Encoding UTF8
Start-Process notepad.exe -ArgumentList "`"$problem`"" -Wait

# ---- logs and settings ----
$logDir = Join-Path $here "logs"
if (Test-Path $logDir) {
    New-Item -ItemType Directory -Force (Join-Path $work "logs") | Out-Null
    Get-ChildItem $logDir -Filter "saintsrow_*.log" | Sort-Object LastWriteTime -Descending | Select-Object -First 3 |
        ForEach-Object { Copy-Item $_.FullName (Join-Path $work "logs") }
    $kb = Join-Path $logDir "kbm_glyphs_log.txt"
    if (Test-Path $kb) { Copy-Item $kb (Join-Path $work "logs") }
}
foreach ($f in "saintsrow.toml", "saintsrow_options.txt", "version.txt") {
    $p = Join-Path $here $f
    if (Test-Path $p) { Copy-Item $p $work }
}

# ---- PC details ----
$info = @()
try {
    $os = Get-CimInstance Win32_OperatingSystem
    $info += "Windows: $($os.Caption) $($os.Version) (build $($os.BuildNumber))"
    $info += "Memory: {0:N1} GB" -f ($os.TotalVisibleMemorySize / 1MB)
} catch {}
try { Get-CimInstance Win32_Processor | ForEach-Object { $info += "Processor: $($_.Name.Trim()) ($($_.NumberOfCores) cores, $($_.NumberOfLogicalProcessors) threads)" } } catch {}
try {
    Get-CimInstance Win32_VideoController | ForEach-Object {
        $info += "Graphics: $($_.Name), driver $($_.DriverVersion) ($($_.DriverDate)), $($_.CurrentHorizontalResolution) x $($_.CurrentVerticalResolution) @ $($_.CurrentRefreshRate) Hz"
    }
} catch {}
# Game version: does the tester's default.xex match the one this build was made from?
try {
    $gameFolderFile = Join-Path $here "game_folder.txt"
    $expectedFile = Join-Path $here "game_version.txt"
    if ((Test-Path $gameFolderFile) -and (Test-Path $expectedFile)) {
        $xex = Join-Path (Get-Content $gameFolderFile -Raw).Trim() "default.xex"
        $match = (Get-FileHash -Algorithm SHA1 -LiteralPath $xex).Hash -eq (Get-Content $expectedFile -Raw).Trim()
        $info += "Game version: $(if ($match) { 'matches this build' } else { 'DIFFERENT from the one this build was made for' })"
    }
} catch {}
$info | Set-Content -Path (Join-Path $work "pc.txt")

# ---- zip ----
$zip = Join-Path ([Environment]::GetFolderPath("Desktop")) "SaintsRow-report-$stamp.zip"
Compress-Archive -Path (Join-Path $work "*") -DestinationPath $zip -Force
Remove-Item $work -Recurse -Force
Start-Process explorer.exe -ArgumentList "/select,`"$zip`""
[System.Windows.Forms.MessageBox]::Show("Report saved on your Desktop:`n`n$(Split-Path -Leaf $zip)`n`nAttach that file to a new issue at github.com/Lewis-Allen-2001/Saints-Row-Recomp/issues (or send it to Lewis). Thanks!", "Saints Row PC", "OK", "Information") | Out-Null
