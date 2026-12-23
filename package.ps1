# package.ps1 - makes the test build zip for friends from the current build (run .\rex_test.ps1 first).
#   .\package.ps1                  -> dist\SaintsRowPC-test-<date>-<commit>.zip  (+ ...-release-notes.md for GitHub)
#   .\package.ps1 -Release         -> the same, plus a draft GitHub release with the zip attached
#
# The zip holds: saintsrow.exe and the SDK DLLs, the Microsoft C++ runtime DLLs, a fresh saintsrow.toml (our defaults, not your own settings),
# tools\kbm_glyphs.exe (makes the keyboard button pictures from the tester's own game files), Play.bat /
# "Report a problem.bat" and their scripts, README.txt, THIRD_PARTY_NOTICES.md, LICENSE-ReXGlue.txt, licenses, version.txt and
# game_version.txt (the fingerprint of the default.xex the build was made from).
# Never in it: game files, kbm_glyphs.bin (made from game textures), logs, your saintsrow_options.txt / game_folder.txt.
param(
    [string]$Sdk = (Join-Path (Split-Path -Parent $PSScriptRoot) "rex-sdk-0.15"),
    # Also create a DRAFT GitHub release with the zip attached (needs the GitHub CLI "gh", signed in). Nothing is
    # public until you press "Publish release" on GitHub.
    [switch]$Release
)
$ErrorActionPreference = "Stop"
$Kit = $PSScriptRoot
$build = Join-Path $Kit "rex\out\build-v15\win-amd64-release"
$exe = Join-Path $build "saintsrow.exe"
$glyphTool = Join-Path $Kit "rex\out\kbm_glyphs\kbm_glyphs.exe"
if (-not (Test-Path $exe)) { Write-Host "saintsrow.exe not found - run .\rex_test.ps1 first." -ForegroundColor Red; exit 1 }
if (-not (Test-Path $glyphTool)) { Write-Host "kbm_glyphs.exe not found (rex\out\kbm_glyphs) - run .\rex_test.ps1 first." -ForegroundColor Red; exit 1 }

$commit = (& git -C $Kit rev-parse --short HEAD).Trim()
$dirty = (& git -C $Kit status --porcelain --untracked-files=no)
$name = "SaintsRowPC-test-$(Get-Date -Format 'yyyyMMdd')-$commit"
$dist = Join-Path $Kit "dist"
$stage = Join-Path $dist $name
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force $stage, (Join-Path $stage "tools"), (Join-Path $stage "logs") | Out-Null

Copy-Item $exe $stage
# The SDK's DLLs, without the graphics driver that shows no picture (for the SDK's own tests).
Get-ChildItem $build -Filter "*.dll" | Where-Object { $_.Name -ne "rexgpu-xenos-null.dll" } | ForEach-Object { Copy-Item $_.FullName $stage }
Copy-Item $glyphTool (Join-Path $stage "tools")

# The Microsoft C++ runtime DLLs next to the exe (Microsoft allows this "app-local" copy), so testers don't have to
# install the Visual C++ Redistributable.
$crt = $null
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vs = (& $vswhere -latest -products * -property installationPath | Select-Object -First 1)
    if ($vs) {
        $crt = Get-ChildItem (Join-Path $vs "VC\Redist\MSVC") -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match '^\d' } | Sort-Object { [version]$_.Name } -Descending |
            ForEach-Object { Get-ChildItem (Join-Path $_.FullName "x64") -Directory -Filter "Microsoft.VC14*.CRT" -ErrorAction SilentlyContinue } |
            Select-Object -First 1
    }
}
if ($crt) {
    Get-ChildItem $crt.FullName -Filter "*.dll" | ForEach-Object { Copy-Item $_.FullName $stage }
    Write-Host "C++ runtime DLLs from $($crt.FullName)"
} else {
    Write-Host "Warning: Visual C++ runtime DLLs not found - testers may need the Visual C++ Redistributable (Play.bat offers it)." -ForegroundColor Yellow
}
Copy-Item (Join-Path $Kit "rex\saintsrow.default.toml") (Join-Path $stage "saintsrow.toml")
foreach ($f in "play.ps1", "Play.bat", "report.ps1", "Report a problem.bat", "README.txt") {
    Copy-Item -LiteralPath (Join-Path $Kit "package\$f") $stage
}
Copy-Item (Join-Path $Kit "THIRD_PARTY_NOTICES.md") $stage
$sdkLicense = Join-Path $Sdk "LICENSE"
if (Test-Path $sdkLicense) { Copy-Item $sdkLicense (Join-Path $stage "LICENSE-ReXGlue.txt") }
else { Write-Host "Warning: $sdkLicense not found - LICENSE-ReXGlue.txt missing from the package" -ForegroundColor Yellow }
# The licences of the libraries inside those DLLs (SDL3, FFmpeg, Dear ImGui, ...), which the SDK installs together.
$libraryLicenses = Join-Path $Sdk "out\install\win-amd64\licenses"
if (Test-Path $libraryLicenses) { Copy-Item $libraryLicenses (Join-Path $stage "licenses") -Recurse }
else { Write-Host "Warning: $libraryLicenses not found - the libraries' licences are missing from the package" -ForegroundColor Yellow }
# The game version this build was made from: a fingerprint (SHA-1) of the default.xex the code was recompiled from.
# Play.bat warns a tester whose default.xex is different (another disc version would crash or misbehave). The
# fingerprint is not game data.
$xex = Join-Path $Kit "rex\assets\default.xex"
if (Test-Path $xex) {
    (Get-FileHash -Algorithm SHA1 -LiteralPath $xex).Hash | Set-Content (Join-Path $stage "game_version.txt")
} else {
    Write-Host "Warning: $xex not found - the package can't check testers' game version." -ForegroundColor Yellow
}
@(
    "Saints Row PC test build $name",
    "Commit $commit$(if ($dirty) { ' (with local changes)' })",
    "Packaged $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
) | Set-Content (Join-Path $stage "version.txt")

$zip = Join-Path $dist "$name.zip"
if (Test-Path $zip) { Remove-Item $zip -Force }
Compress-Archive -Path $stage -DestinationPath $zip
Remove-Item $stage -Recurse -Force
$mb = (Get-Item $zip).Length / 1MB
Write-Host ("Package: {0} ({1:N0} MB)" -f $zip, $mb) -ForegroundColor Green
if ($dirty) { Write-Host "Note: the kit has uncommitted changes - version.txt says so." -ForegroundColor Yellow }

# Release notes for the GitHub release page (from package\release_notes.md).
$notes = Join-Path $dist "$name-release-notes.md"
(Get-Content -Raw (Join-Path $Kit "package\release_notes.md")).Replace("{VERSION}", "$(Get-Date -Format 'yyyy-MM-dd') ($commit)").Replace("{ZIP}", "$name.zip") |
    Set-Content -Path $notes -Encoding UTF8
Write-Host "Release notes: $notes"

if ($Release) {
    if (-not (Get-Command gh -ErrorAction SilentlyContinue)) {
        Write-Host "GitHub CLI (gh) not found - install it (winget install GitHub.cli), run 'gh auth login', or upload the zip by hand." -ForegroundColor Yellow
        exit 1
    }
    $tag = "test-$(Get-Date -Format 'yyyyMMdd')-$commit"
    & gh release create $tag $zip --draft --prerelease --title "Test build $(Get-Date -Format 'yyyy-MM-dd') ($commit)" --notes-file $notes --target $commit
    if ($LASTEXITCODE -eq 0) { Write-Host "Draft release $tag created - check it on GitHub, then press 'Publish release'." -ForegroundColor Green }
}
