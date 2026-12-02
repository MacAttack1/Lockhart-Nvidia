@echo off
rem Double-click to check and install everything Lockhart needs (asks for administrator rights).
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0prereqs.ps1"
