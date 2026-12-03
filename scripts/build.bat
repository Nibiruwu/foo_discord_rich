@echo off
setlocal
set PLATFORM=%1
if "%PLATFORM%"=="" set PLATFORM=x64
set CONFIG=%2
if "%CONFIG%"=="" set CONFIG=Release

call "D:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\Tools\VsDevCmd.bat"
if errorlevel 1 exit /b %errorlevel%

echo.
echo === Building %CONFIG% ^| %PLATFORM% ===
msbuild "%~dp0..\workspaces\foo_discord_rich.sln" -p:Configuration=%CONFIG% -p:Platform=%PLATFORM% -p:PlatformToolset=v145 -p:WindowsTargetPlatformVersion=10.0.26100.0
if errorlevel 1 exit /b %errorlevel%

echo.
echo === Packaging Component ===
"%~dp0..\.venv\bin\python.exe" "%~dp0pack_component.py" --platform %PLATFORM% --configuration %CONFIG%
if errorlevel 1 exit /b %errorlevel%
