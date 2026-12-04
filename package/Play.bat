@echo off
title Saints Row PC
if not exist "%~dp0saintsrow.exe" (
  echo.
  echo   Please unzip the download first:
  echo     1. Right-click the zip file and choose "Extract All...".
  echo     2. Open the new folder and double-click Play.bat there.
  echo.
  pause
  exit /b 1
)
echo Starting Saints Row...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0play.ps1"
if errorlevel 1 pause
