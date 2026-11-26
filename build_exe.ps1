# Builds SaintsRowPC.exe from the recompiled code + runtime.
#   powershell -ExecutionPolicy Bypass -File .\build_exe.ps1 *>&1 | Tee-Object build_log.txt
# The first build compiles ~120 MB of generated C++ and can take a long time (30-90+ minutes).
try {
$ErrorActionPreference = "Continue"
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
$start = Get-Date
# Hooks: for every game function listed in runtime\hooks.txt, remove the game's own (weak) copy of
# the name so the replacement written in the runtime is the one that gets used.
if (Test-Path runtime\hooks.txt) {
  foreach ($h in Get-Content runtime\hooks.txt) {
    $h = $h.Trim().ToUpper(); if (!$h -or $h.StartsWith("#")) { continue }
    $weak = "__attribute__((alias(`"__imp__sub_$h`"))) PPC_WEAK_FUNC(sub_$h);"
    $hit = Select-String -Path ppc\ppc_recomp.*.cpp -SimpleMatch $weak -List | Select-Object -First 1
    if ($hit) {
      $txt = [IO.File]::ReadAllText($hit.Path)
      $txt = $txt.Replace($weak, "PPC_EXTERN_FUNC(sub_$h); // replaced by the runtime (hooks.txt)")
      [IO.File]::WriteAllText($hit.Path, $txt, (New-Object Text.UTF8Encoding($false)))
      Write-Host "hooked sub_$h (in $(Split-Path $hit.Path -Leaf))"
    } elseif (Select-String -Path ppc\ppc_recomp.*.cpp -SimpleMatch "PPC_EXTERN_FUNC(sub_$h); // replaced" -List -Quiet) {
      Write-Host "sub_$h already hooked"
    } else { Write-Host "WARNING: could not find sub_$h to hook" -ForegroundColor Yellow }
  }
}
# Keep XenonRecomp's XEX loader in step with our patched copy (only copy when it changed, to avoid rebuilds).
$xexDst = "deps\XenonRecomp\XenonUtils\xex.cpp"
if ((Test-Path $xexDst) -and ((Get-FileHash patches\xex.cpp).Hash -ne (Get-FileHash $xexDst).Hash)) {
  Copy-Item -Force patches\xex.cpp $xexDst; Write-Host "updated the XEX loader from patches\xex.cpp"
}
cmake -S runtime -B runtime\build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER="$llvm\lld-link.exe"
if ($LASTEXITCODE) { Write-Host "CMake configure failed" -ForegroundColor Red; exit 1 }
# -k 0: keep going past errors so we see all of them in one go
cmake --build runtime\build --target SaintsRowPC -- -k 0
$ok = ($LASTEXITCODE -eq 0) -and (Test-Path runtime\build\SaintsRowPC.exe)
$mins = [int]((Get-Date) - $start).TotalMinutes
if ($ok) { Write-Host "`nBUILD OK in $mins min: runtime\build\SaintsRowPC.exe" -ForegroundColor Green }
else { Write-Host "`nBUILD FAILED after $mins min - tell Claude 'done' so it can read build_log.txt" -ForegroundColor Red; exit 1 }
} finally { Set-Location $PSScriptRoot }   # always end back in the SR-PC-Kit folder
