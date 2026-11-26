# Runs the game with intro videos hidden, to see if it moves on to the next screen.
try {
Set-Location "$PSScriptRoot\runtime\build"
$t = Get-Date
.\SaintsRowPC.exe --skip-videos
$code = $LASTEXITCODE
$secs = [int]((Get-Date) - $t).TotalSeconds
$msg = "-- exe ended after $secs s with exit code $code (0x{0:X8})" -f $code
Add-Content saintsrow_log.txt $msg
Write-Host "`n$msg"
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
