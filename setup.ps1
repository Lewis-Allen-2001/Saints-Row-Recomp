# Run from "x64 Native Tools Command Prompt for VS 2022":
#   powershell -ExecutionPolicy Bypass -File .\setup.ps1
try {
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot
$llvm = "C:\Program Files\LLVM\bin"
if (Test-Path "$llvm\clang-cl.exe") { $env:PATH = "$llvm;$env:PATH" }
if (!(Get-Command clang-cl -ErrorAction SilentlyContinue)) { throw "clang-cl not found. Run: winget install LLVM.LLVM  (then reopen this window)" }
if (!(Get-Command cl -ErrorAction SilentlyContinue)) {
  # Load the Visual Studio C++ environment automatically (same as the "x64 Native Tools" window)
  $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
  if (!(Test-Path $vswhere)) { throw "Visual Studio Build Tools are not installed. Run: winget install Microsoft.VisualStudio.2022.BuildTools --override `"--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended --passive`"" }
  $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
  if (!$vs) { throw "Visual Studio is installed but the C++ tools are missing. Open 'Visual Studio Installer', click Modify, and tick 'Desktop development with C++'." }
  Write-Host "Loading Visual Studio tools from $vs"
  cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($matches[1])" -Value $matches[2] }
  }
  if (Test-Path "$llvm\clang-cl.exe") { $env:PATH = "$llvm;$env:PATH" }
  if (!(Get-Command cl -ErrorAction SilentlyContinue)) { throw "Could not load the Visual Studio tools. Open 'x64 Native Tools Command Prompt for VS 2022' and run this again from there." }
}
New-Item -ItemType Directory -Force deps | Out-Null
foreach ($r in "XenonRecomp","XenosRecomp") {
  if (!(Test-Path "deps\$r")) { git clone --recurse-submodules "https://github.com/hedge-dev/$r.git" "deps\$r" }
  # Our fix to XenonRecomp's XEX loader (basic-compression buffer was too small for this game's image)
  if ($r -eq "XenonRecomp") { Copy-Item -Force "patches\xex.cpp" "deps\XenonRecomp\XenonUtils\xex.cpp" }
  if (Test-Path "deps\$r\build") { Remove-Item -Recurse -Force "deps\$r\build" }
  cmake -S "deps\$r" -B "deps\$r\build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl
  if ($LASTEXITCODE) { throw "CMake configure failed for $r" }
  cmake --build "deps\$r\build"
  if ($LASTEXITCODE) { throw "Build failed for $r" }
}
$analyse = Get-ChildItem deps\XenonRecomp\build -Recurse -Filter XenonAnalyse.exe | Select-Object -First 1
if (!$analyse) { throw "XenonAnalyse.exe was not built" }
& $analyse.FullName "..\Saints Row (World) (En,Fr,De,Es,It)\default.xex" "recomp\switch_tables.toml"
Write-Host "`nDone. Tools built and switch tables written to recomp\switch_tables.toml" -ForegroundColor Green
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
