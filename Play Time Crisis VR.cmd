@echo off
rem Starts without a command window. To see what it reports, run:  py vr\start.py
title Time Crisis: Project Titan VR
cd /d "%~dp0"
where pyw >nul 2>&1
if errorlevel 1 (
  echo Python is missing. Install it from python.org, then try again.
  pause
  exit /b 1
)
start "" pyw vr\start.py %*
