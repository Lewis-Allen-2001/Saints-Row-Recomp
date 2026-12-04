@echo off
title Saints Row PC - report a problem
if not exist "%~dp0report.ps1" (
  echo Please unzip the download first, then use "Report a problem.bat" in the unzipped folder.
  pause
  exit /b 1
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0report.ps1"
