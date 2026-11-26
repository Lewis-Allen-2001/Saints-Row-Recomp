# Prints the bytes Claude needs (jump table + nearby strings) to peek_output.txt, and shows free space on D:
#   powershell -ExecutionPolicy Bypass -File .\peek.ps1
try {
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
$llvm = "C:\Program Files\LLVM\bin"
if (Test-Path "$llvm\clang-cl.exe") { $env:PATH = "$llvm;$env:PATH" }
if (!(Get-Command cl -ErrorAction SilentlyContinue)) {
  $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
  $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] }
  }
  if (Test-Path "$llvm\clang-cl.exe") { $env:PATH = "$llvm;$env:PATH" }
}
$d = Get-PSDrive D
$free = "Free space on D: {0:N1} GB of {1:N1} GB" -f ($d.Free/1GB), (($d.Used+$d.Free)/1GB)
Write-Host $free -ForegroundColor Yellow
cmake --build tools\xexdump\build --target xexdump
if ($LASTEXITCODE) { throw "xexdump build failed" }
$xex = "..\Saints Row (World) (En,Fr,De,Es,It)\default.xex"
# jump table (29 halfwords), the string/data pointers the function loads, and the function's own code
$out = & tools\xexdump\build\xexdump.exe $xex --peek 8203B880 40 82088F00 300 82654520 1490 2>&1
@($free) + ($out | ForEach-Object { "$_" }) | Set-Content peek_output.txt
Write-Host "Done - wrote peek_output.txt" -ForegroundColor Green
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
