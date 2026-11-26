# One-time: turn this folder into a git copy of the GitHub repo, so `git pull` (or test.ps1) brings in
# Claude's changes. Only files that are in the repo are replaced; game files, ppc\, deps\, builds and
# logs are ignored by git and left alone.
try {
Set-Location $PSScriptRoot
if (!(Get-Command git -ErrorAction SilentlyContinue)) { throw "Git is not installed. Install it from https://git-scm.com/download/win and run this again." }

# Git refuses folders on some drives unless they are marked safe for this user.
$here = ($PSScriptRoot -replace '\\', '/')
if (-not ((git config --global --get-all safe.directory) -contains $here)) { git config --global --add safe.directory $here }

if (!(Test-Path .git)) { git init -b main | Out-Null; Write-Host "Created a git copy in $PSScriptRoot" }
if (-not (git remote)) { git remote add origin https://github.com/Lewis-Allen-2001/Saints-Row-Recomp.git }

Write-Host "== Downloading from GitHub (a sign-in window may open the first time)" -ForegroundColor Cyan
git fetch origin
if ($LASTEXITCODE) { throw "Could not download from GitHub. If a sign-in window opened, finish signing in and run this again." }

git reset --hard origin/main
git branch --set-upstream-to=origin/main main | Out-Null
Write-Host "`nDone. This folder now matches the GitHub repo; .\test.ps1 pulls the latest changes before each test." -ForegroundColor Green
git log --oneline -3
} finally { Set-Location $PSScriptRoot }
