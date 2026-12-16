@echo off
rem Runs build_cores.py with a Python 3 that works: "python" alone can be the Microsoft
rem Store's placeholder, which only says that Python is not installed.
set "GCN_PY="
for %%p in ("py -3" "python" "python3") do if not defined GCN_PY (
    %%~p -c "import sys; sys.exit(sys.version_info[0] != 3)" >nul 2>nul && set "GCN_PY=%%~p"
)
if not defined GCN_PY (
    echo Python 3 was not found. See README.md for what the build needs.
    exit /b 1
)
%GCN_PY% "%~dp0build_cores.py" %*
