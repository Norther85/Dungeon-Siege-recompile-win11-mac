@echo off
rem Double-click (or run) to check, build and install: the same as build.ps1, whose
rem options pass through (build.cmd -CheckOnly, build.cmd -Restore, ...).
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*
if "%~1"=="" pause
