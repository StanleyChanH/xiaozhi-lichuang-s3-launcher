@echo off
rem ESP-IDF environment for tools\build.cmd. Copy this file to tools\idf_env.cmd (which
rem git ignores) and fill in your paths. tools\build.cmd calls it when IDF_PATH is not
rem set, that is, outside an "ESP-IDF Command Prompt".
rem
rem MSYSTEM must be cleared: export.bat refuses to run from an MSYS shell.
set "MSYSTEM="

rem Where the ESP-IDF tools (toolchains, cmake, ninja) were installed.
set "IDF_TOOLS_PATH=D:\esp\tools"

rem Only if the Python that created the ESP-IDF environment is not the first on PATH.
set "PATH=D:\esp\py;%PATH%"

set "PYTHONUTF8=1"
set "PYTHONIOENCODING=utf-8"

rem Only if the network needs a proxy to reach GitHub and components.espressif.com.
rem set "HTTPS_PROXY=http://127.0.0.1:7890"
rem set "HTTP_PROXY=http://127.0.0.1:7890"

rem Where tools\source.py prepares the Xiaozhi sources. Use a path without non-ASCII
rem characters: the xtensa toolchain cannot handle them. Default: ..\xiaozhi-esp32 next
rem to this repository.
set "XIAOZHI_SRC=D:\esp\xiaozhi-esp32"

call "D:\esp\esp-idf\export.bat" >nul 2>&1
if errorlevel 1 (
    echo [idf_env] export.bat failed
    exit /b 1
)
