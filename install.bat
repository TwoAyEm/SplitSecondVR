@echo off
rem Copies the SplitSecondVR proxy d3d9.dll next to SplitSecond.exe.  Run uninstall.bat to remove it again.
setlocal
set "HERE=%~dp0"
set "GAME=%HERE%..\"
if not exist "%GAME%SplitSecond.exe" ( echo SplitSecond.exe not found in "%GAME%". Keep this folder inside the Split Second install folder. & pause & exit /b 1 )
if not exist "%HERE%d3d9.dll" ( echo d3d9.dll is not in "%HERE%" - run source\build.bat first. & pause & exit /b 1 )
copy /Y "%HERE%d3d9.dll" "%GAME%d3d9.dll" >nul && echo Installed. Start SteamVR ^(your OpenXR runtime if SplitSecondVR.ini says Api=openxr^) and then launch Split Second from Steam; the log is SplitSecondVR\SplitSecondVR.log.
pause
