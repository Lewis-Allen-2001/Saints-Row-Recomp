# Rebuilds xexdump and writes the decrypted game image to recomp\default.bin
#   powershell -ExecutionPolicy Bypass -File .\dump.ps1 *>&1 | Tee-Object dump_log.txt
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
cmake --build tools\xexdump\build --target xexdump
if ($LASTEXITCODE) { throw "xexdump build failed" }
$bin = (Resolve-Path recomp).Path + "\default.bin"
& tools\xexdump\build\xexdump.exe "..\Saints Row (World) (En,Fr,De,Es,It)\default.xex" $bin
Write-Host ("default.bin is now {0:N0} bytes" -f (Get-Item $bin).Length) -ForegroundColor Green
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
