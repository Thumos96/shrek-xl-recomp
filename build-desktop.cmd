@echo off
rem Configure and build the desktop executable (SDL2 window, OpenGL renderer, audio,
rem controllers) into build\ from the Visual Studio x64 environment. The first configure
rem builds SDL2 from source once, into %LOCALAPPDATA%\gcn-recomp.
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DGCN_OPENXR=OFF -DGAME_ISO=rom/game.iso || exit /b 1
cmake --build build --target shrekxl
