@echo off
rem Play the desktop build with every level load's memory saved to
rem build\restart_ram_last.bin (GCN_RESTART_RAM_SAVE in gcn-recomp docs/diagnostics.md).
rem Copied to build\restart_ram.bin, that file starts the next run in the same level.
cd /d "%~dp0build"
set GCN_RESTART_RAM_SAVE=1
shrekxl.exe %*
