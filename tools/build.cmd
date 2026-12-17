@echo off
rem usage: build.cmd [options of build.py]
rem Examples:
rem   build.cmd                               firmware\ from the pinned Xiaozhi release
rem   build.cmd --out D:\fw --zip D:\fw.zip
rem Needs an ESP-IDF environment: start this from an "ESP-IDF Command Prompt", or put
rem your paths into tools\idf_env.cmd (copy idf_env.example.cmd).
setlocal
if not defined IDF_PATH (
    if not exist "%~dp0idf_env.cmd" (
        echo tools\idf_env.cmd not found: copy tools\idf_env.example.cmd to tools\idf_env.cmd
        echo and fill in your ESP-IDF paths, or start this from an ESP-IDF command prompt.
        exit /b 1
    )
    call "%~dp0idf_env.cmd"
    if errorlevel 1 exit /b 1
)
python "%~dp0build.py" %*
exit /b %ERRORLEVEL%
