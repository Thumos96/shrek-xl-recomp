@echo off
rem Configure and build the desktop executable (SDL2 window, OpenGL renderer, audio,
rem controllers) into build\ from the Visual Studio x64 environment. The first configure
rem builds SDL2 from source once, into %LOCALAPPDATA%\gcn-recomp. Uses half the CPU's
rem cores and not the first one (build_cores.py); --jobs N for another number.
cd /d "%~dp0"

rem The newest Visual Studio (or its Build Tools) with the C++ tools, found by vswhere,
rem which every Visual Studio installer since 2017 puts in the same place.
set "GCN_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "GCN_VSDIR="
if exist "%GCN_VSWHERE%" (
    for /f "usebackq delims=" %%i in (`"%GCN_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "GCN_VSDIR=%%i"
)
if not defined GCN_VSDIR (
    echo No Visual Studio with the C++ tools was found. Install the Visual Studio Build Tools
    echo with "Desktop development with C++"; see README.md.
    exit /b 1
)
call "%GCN_VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

for %%t in (cmake ninja) do (
    where %%t >nul 2>nul || (
        echo %%t was not found. See README.md for what the build needs.
        exit /b 1
    )
)

call "%~dp0build_cores.cmd" %* -- cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGCN_OPENXR=OFF -DGAME_ISO=rom/game.iso || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake --build build --target shrekxl
