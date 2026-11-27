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
$hookStamp = "ppc\.hooks_applied"
$hooksHash = if (Test-Path runtime\hooks.txt) { (Get-FileHash runtime\hooks.txt).Hash } else { "" }
$firstPpc = Get-ChildItem ppc\ppc_recomp.*.cpp | Sort-Object LastWriteTime -Descending | Select-Object -First 1
$hooksUpToDate = (Test-Path $hookStamp) -and ((Get-Content $hookStamp -Raw).Trim() -eq $hooksHash) -and
                 $firstPpc -and ((Get-Item $hookStamp).LastWriteTime -ge $firstPpc.LastWriteTime)
if ($hooksUpToDate) { Write-Host "hooks: already in place (hooks.txt unchanged)" }
elseif (Test-Path runtime\hooks.txt) {
  # One pass over the generated files (reading each once) instead of searching all of them per hook.
  $hooks = @(Get-Content runtime\hooks.txt | ForEach-Object { $_.Trim().ToUpper() } | Where-Object { $_ -and !$_.StartsWith("#") })
  $pending = [System.Collections.Generic.HashSet[string]]::new([string[]]$hooks)
  $already = 0; $new = 0
  foreach ($f in Get-ChildItem ppc\ppc_recomp.*.cpp) {
    if ($pending.Count -eq 0) { break }
    $txt = [IO.File]::ReadAllText($f.FullName); $changed = $false
    foreach ($h in @($pending)) {
      $weak = "__attribute__((alias(`"__imp__sub_$h`"))) PPC_WEAK_FUNC(sub_$h);"
      if ($txt.Contains($weak)) {
        $txt = $txt.Replace($weak, "PPC_EXTERN_FUNC(sub_$h); // replaced by the runtime (hooks.txt)")
        $changed = $true; $new++; [void]$pending.Remove($h)
        Write-Host "hooked sub_$h (in $($f.Name))"
      } elseif ($txt.Contains("PPC_EXTERN_FUNC(sub_$h); // replaced")) { $already++; [void]$pending.Remove($h) }
    }
    if ($changed) { [IO.File]::WriteAllText($f.FullName, $txt, (New-Object Text.UTF8Encoding($false))) }
  }
  Write-Host "hooks: $new new, $already already in place"
  foreach ($h in $pending) { Write-Host "WARNING: could not find sub_$h to hook" -ForegroundColor Yellow }
  if ($pending.Count -eq 0) { Set-Content -Path $hookStamp -Value $hooksHash }   # skip this step next time
}
# Keep XenonRecomp's XEX loader in step with our patched copy (only copy when it changed, to avoid rebuilds).
$xexDst = "deps\XenonRecomp\XenonUtils\xex.cpp"
if ((Test-Path $xexDst) -and ((Get-FileHash patches\xex.cpp).Hash -ne (Get-FileHash $xexDst).Hash)) {
  Copy-Item -Force patches\xex.cpp $xexDst; Write-Host "updated the XEX loader from patches\xex.cpp"
}
# FFmpeg for XMA sound (first build only): a ready-made Windows build (LGPL, shared libraries) into deps\ffmpeg
if (!(Test-Path "deps\ffmpeg\include\libavcodec\avcodec.h")) {
  Write-Host "Downloading FFmpeg for game sound (about 100 MB, first time only)..." -ForegroundColor Cyan
  try {
    $ProgressPreference = "SilentlyContinue"
    # Ask GitHub for the current file names (they change with each FFmpeg version): a 64-bit Windows, LGPL, shared
    # build of a release version (n7.x / n8.x...), else the newest "master" one
    $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/BtbN/FFmpeg-Builds/releases/latest" -UseBasicParsing
    $assets = @($rel.assets | Where-Object { $_.name -match 'win64-lgpl-shared.*\.zip$' })
    $pick = $assets | Where-Object { $_.name -match '^ffmpeg-n\d' } | Sort-Object name -Descending | Select-Object -First 1
    if (!$pick) { $pick = $assets | Select-Object -First 1 }
    if (!$pick) { throw "no win64-lgpl-shared build listed" }
    $ffUrl = $pick.browser_download_url
    Write-Host "  $($pick.name)"
    Invoke-WebRequest -Uri $ffUrl -OutFile "deps\ffmpeg.zip" -UseBasicParsing
    if (Test-Path "deps\ffmpeg_tmp") { Remove-Item -Recurse -Force "deps\ffmpeg_tmp" }
    Expand-Archive "deps\ffmpeg.zip" -DestinationPath "deps\ffmpeg_tmp" -Force
    $inner = Get-ChildItem "deps\ffmpeg_tmp" -Directory | Select-Object -First 1
    if (Test-Path "deps\ffmpeg") { Remove-Item -Recurse -Force "deps\ffmpeg" }
    Move-Item $inner.FullName "deps\ffmpeg"
    Remove-Item -Recurse -Force "deps\ffmpeg_tmp", "deps\ffmpeg.zip"
    Write-Host "FFmpeg ready in deps\ffmpeg" -ForegroundColor Green
  } catch {
    Write-Host "FFmpeg download failed ($($_.Exception.Message)) - building without game sound" -ForegroundColor Yellow
  }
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
