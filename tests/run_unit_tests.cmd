@echo off
setlocal
call "%~dp0..\build.cmd" tests
if errorlevel 1 exit /b 1

rem optional argument: cpu or gpu runs only that half. the gpu half needs an nvidia rtx card and runtime\nvngx_latewarp.dll
"%~dp0unit_tests.exe" %*
