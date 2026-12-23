@echo off
title Silent Hill 2 - Generador de sh2_recomp.so
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0builder\generate_bin.ps1"
echo.
pause
