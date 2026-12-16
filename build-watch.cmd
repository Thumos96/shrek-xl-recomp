@echo off
rem The desktop executable built with GCN_WATCH (gcn-recomp docs/diagnostics.md): store
rem histograms (GCN_STORE_HIST) and writer watches (GCN_WATCH_ADDR), for finding the
rem game's per-frame steps. Slower; into build-watch\.
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake -S . -B build-watch -G Ninja -DCMAKE_BUILD_TYPE=Release -DGCN_OPENXR=OFF -DGAME_ISO=rom/game.iso "-DCMAKE_C_FLAGS=/DGCN_WATCH" "-DCMAKE_CXX_FLAGS=/DGCN_WATCH /EHsc" || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake --build build-watch --target shrekxl
