@echo off
setlocal
chcp 65001 >nul
if not exist "%~dp0python\python.exe" (
  echo Please extract the whole ZIP before opening this tool.
  pause
  exit /b 2
)
"%~dp0python\python.exe" -X utf8 "%~dp0tools\winflash.py" %*
set "RC=%errorlevel%"
if "%~1"=="" pause
exit /b %RC%

