# Step 2: decrypt the XEX, fill in the config automatically, and run XenonRecomp.
#   powershell -ExecutionPolicy Bypass -File .\step2.ps1 *>&1 | Tee-Object step2_log.txt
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
$xex = "..\Saints Row (World) (En,Fr,De,Es,It)\default.xex"

Write-Host "== Building xexdump" -ForegroundColor Cyan
cmake -S tools\xexdump -B tools\xexdump\build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
if ($LASTEXITCODE) { throw "xexdump configure failed" }
cmake --build tools\xexdump\build --target xexdump
if ($LASTEXITCODE) { throw "xexdump build failed" }

Write-Host "== Decrypting default.xex and finding addresses" -ForegroundColor Cyan
$lines = & tools\xexdump\build\xexdump.exe $xex "recomp\default.bin"
$code = $LASTEXITCODE
$lines | ForEach-Object { Write-Host "  $_" }
if ($code -eq 1) { throw "xexdump could not load the XEX" }

$cfg = Get-Content recomp\saintsrow_config.toml
foreach ($l in $lines) {
  if ($l -match '^(\w+_address) = (0x[0-9A-Fa-f]+)$') {
    $name = $matches[1]; $val = $matches[2]
    $cfg = $cfg -replace "^$name\s*=.*", "$name = $val"
  }
}
Set-Content recomp\saintsrow_config.toml $cfg
if ($code -eq 2) { throw "Some addresses were not found (see 'not found' above). Send this log to Claude." }

Write-Host "== Running XenonRecomp (this can take a long time)" -ForegroundColor Cyan
New-Item -ItemType Directory -Force ppc | Out-Null
$recomp = Get-ChildItem deps\XenonRecomp\build -Recurse -Filter XenonRecomp.exe | Select-Object -First 1
& $recomp.FullName "recomp\saintsrow_config.toml" "deps\XenonRecomp\XenonUtils\ppc_context.h"
if ($LASTEXITCODE) { throw "XenonRecomp reported an error (exit $LASTEXITCODE)" }
$n = (Get-ChildItem ppc -Filter *.cpp).Count
Write-Host "`nDone. XenonRecomp wrote $n C++ files to the ppc folder." -ForegroundColor Green
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
