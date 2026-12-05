@echo off
rem Put this file in the same folder as vrprobe.dll and SDL3_real.dll (build\Release\mod).
rem Edit GAMEDIR below if Dirt Town is installed somewhere else.
set "GAMEDIR=E:\Games\SteamLibrary\steamapps\common\Dirt Town Demo"

set "SDL3_DYNAMIC_API=%~dp0vrprobe.dll"

if not exist "%SDL3_DYNAMIC_API%" (echo vrprobe.dll not found next to this file & pause & exit /b 1)
if not exist "%~dp0SDL3_real.dll" (echo SDL3_real.dll not found next to this file & pause & exit /b 1)
if not exist "%GAMEDIR%\dirttown.exe" (echo dirttown.exe not found in "%GAMEDIR%" - edit GAMEDIR in this file & pause & exit /b 1)

echo Using %SDL3_DYNAMIC_API%
cd /d "%GAMEDIR%"
dirttown.exe
echo.
echo Game exited. Log should be at %~dp0vrprobe.log
pause
