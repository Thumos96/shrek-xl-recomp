@echo off
rem Configure and build the headless benchmark from the Visual Studio x64 environment.
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DGCN_BENCH_ONLY=ON -DGAME_ISO=rom/game.iso || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake --build build-bench --target shrekxl_bench
