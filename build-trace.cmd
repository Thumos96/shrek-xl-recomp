@echo off
rem The headless benchmark with a guest call stack (GCN_TRACE_CALLS): crash dumps name
rem the guest functions. Slower; for bring-up.
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake -S . -B build-trace -G Ninja -DCMAKE_BUILD_TYPE=Release -DGCN_BENCH_ONLY=ON -DGCN_TRACE_CALLS=ON -DGAME_ISO=rom/game.iso || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake --build build-trace --target shrekxl_bench
