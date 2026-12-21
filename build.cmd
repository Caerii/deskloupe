@echo off
rem Builds DeskLoupe with CMake + Ninja from a Visual Studio developer environment.
rem Usage: build.cmd [Release|Debug]   (output in build\)
setlocal
set CONFIG=%~1
if "%CONFIG%"=="" set CONFIG=Release
where cl >nul 2>nul
if errorlevel 1 (
  for /f "usebackq delims=" %%i in (`call "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set VSDIR=%%i
)
if defined VSDIR call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=%CONFIG% || exit /b 1
cmake --build build || exit /b 1
ctest --test-dir build --output-on-failure || exit /b 1
echo Built build\DeskLoupe.exe
