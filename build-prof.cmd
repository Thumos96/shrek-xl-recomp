@echo off
rem The desktop executable as build-desktop.cmd makes it, with a PDB beside it (/Zi,
rem /DEBUG), for GCN_PROFILE (gcn-recomp docs/diagnostics.md, "Measuring the guest").
rem Into build-prof\.
cd /d "%~dp0"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake -S . -B build-prof -G Ninja -DCMAKE_BUILD_TYPE=Release -DGCN_OPENXR=OFF -DGAME_ISO=rom/game.iso "-DCMAKE_C_FLAGS=/Zi" "-DCMAKE_CXX_FLAGS=/Zi /EHsc" "-DCMAKE_EXE_LINKER_FLAGS=/DEBUG /OPT:REF /OPT:ICF" || exit /b 1
call "%~dp0build_cores.cmd" %* -- cmake --build build-prof --target shrekxl
