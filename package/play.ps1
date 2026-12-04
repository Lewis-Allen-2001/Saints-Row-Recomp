# play.ps1 - starts the Saints Row PC test build (Play.bat runs this).
# The first time, it asks for your own Saints Row (Xbox 360) game folder and checks the PC can run the game.
# It also makes the keyboard button pictures from your game files.
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
Add-Type -AssemblyName System.Windows.Forms
function Fail($text) {
    [System.Windows.Forms.MessageBox]::Show($text, "Saints Row PC", "OK", "Error") | Out-Null
    exit 1
}

# ---- this PC ----
Add-Type -Namespace SrPc -Name Cpu -MemberDefinition '[DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint feature);'
if (-not [SrPc.Cpu]::IsProcessorFeaturePresent(40)) {   # PF_AVX2_INSTRUCTIONS_AVAILABLE
    Fail "This build needs a processor with AVX2 (Intel 4th generation / AMD Ryzen or newer). This PC's processor doesn't have it, so the game can't run here."
}
$sys = [Environment]::GetFolderPath("System")
if (-not (Test-Path (Join-Path $sys "vcruntime140_1.dll")) -or -not (Test-Path (Join-Path $sys "msvcp140.dll"))) {
    $r = [System.Windows.Forms.MessageBox]::Show("The Microsoft Visual C++ Redistributable (x64) is needed and doesn't seem to be installed.`n`nOpen the download page now? Install it, then start Play.bat again.", "Saints Row PC", "YesNo", "Warning")
    if ($r -eq "Yes") { Start-Process "https://aka.ms/vs/17/release/vc_redist.x64.exe" }
    exit 1
}

# ---- the game folder ----
function Test-GameFolder($p) { $p -and (Test-Path (Join-Path $p "default.xex")) -and (Test-Path (Join-Path $p "packfiles")) }
$cfg = Join-Path $here "game_folder.txt"
$game = if (Test-Path $cfg) { (Get-Content $cfg -Raw).Trim() } else { "" }
if (-not (Test-GameFolder $game)) {
    $d = New-Object System.Windows.Forms.FolderBrowserDialog
    $d.Description = "Choose your Saints Row (Xbox 360) game folder: the one with default.xex and the packfiles folder in it."
    $d.ShowNewFolderButton = $false
    if ($d.ShowDialog() -ne "OK") { exit 1 }
    $game = $d.SelectedPath
    if (-not (Test-GameFolder $game)) { Fail "That folder doesn't have default.xex and a packfiles folder in it.`n`n$game`n`nChoose the folder of your extracted Xbox 360 game." }
    Set-Content -Path $cfg -Value $game
}

# ---- keyboard button pictures (made once from your game files) ----
$logs = Join-Path $here "logs"
New-Item -ItemType Directory -Force $logs | Out-Null
$bin = Join-Path $here "kbm_glyphs.bin"
$tool = Join-Path $here "tools\kbm_glyphs.exe"
if (-not (Test-Path $bin) -and (Test-Path $tool)) {
    & $tool (Join-Path $game "packfiles") $bin *> (Join-Path $logs "kbm_glyphs_log.txt")
}

# ---- start ----
Start-Process -FilePath (Join-Path $here "saintsrow.exe") -ArgumentList "--game_data_root=`"$game`"" -WorkingDirectory $here
