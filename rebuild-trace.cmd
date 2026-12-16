@echo off
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake --build build-trace --target shrekxl_bench
