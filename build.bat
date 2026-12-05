@echo off
setlocal
cd /d "%~dp0"

set "VS_DIR=C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
if not exist "%VS_DIR%\VC\Auxiliary\Build\vcvars64.bat" (
    for %%E in (Community Professional Enterprise BuildTools) do (
        if exist "C:\Program Files\Microsoft Visual Studio\2022\%%E\VC\Auxiliary\Build\vcvars64.bat" (
            set "VS_DIR=C:\Program Files\Microsoft Visual Studio\2022\%%E"
        )
    )
)

if not exist "%VS_DIR%\VC\Auxiliary\Build\vcvars64.bat" (
    echo [ERROR] Visual Studio 2022 VC tools not found.
    exit /b 1
)

call "%VS_DIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1

set "CMAKE=%VS_DIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set "NINJA=%VS_DIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"

"%CMAKE%" -S . -B build -G Ninja -DCMAKE_MAKE_PROGRAM="%NINJA%" -DCMAKE_BUILD_TYPE=Release
if errorlevel 1 exit /b 1

rem Always --clean-first so header layout changes never cause stale .obj ODR crashes under localized cl.exe
"%CMAKE%" --build build --config Release --clean-first
if errorlevel 1 exit /b 1

echo.
echo [SUCCESS] Build finished.
powershell -ExecutionPolicy Bypass -File "%~dp0pack_single_exe.ps1"
if errorlevel 1 exit /b 1
endlocal