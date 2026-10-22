@echo off
rem Removes the SplitSecondVR proxy d3d9.dll from the game folder: Split Second runs flat and untouched again.
setlocal
set "GAME=%~dp0..\"
if exist "%GAME%d3d9.dll" ( del /Q "%GAME%d3d9.dll" && echo Removed %GAME%d3d9.dll ) else ( echo Nothing to remove. )
pause
