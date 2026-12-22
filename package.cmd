@echo off
setlocal
rem package.cmd 1.0.0  builds the mod and packs release\Deadlock-Reflex2-v1.0.0.zip, the ready-made download
rem never zip the folder bin by hand: it also holds nvidia's runtime, which must not be passed on, and a log with your folder names
set "VERSION=%~1"
if not defined VERSION goto :usage
for /f "delims=0123456789." %%i in ("%VERSION%") do goto :usage
for %%i in ("%~dp0.") do set "PROJ=%%~fi"
set "NAME=Deadlock-Reflex2-v%VERSION%"
set "DIR=%PROJ%\release\%NAME%"

call "%PROJ%\build.cmd"
if errorlevel 1 exit /b 1

if exist "%DIR%" rmdir /S /Q "%DIR%"
if exist "%DIR%.zip" del "%DIR%.zip"
xcopy /E /I /Q /Y "%PROJ%\package" "%DIR%" >nul
if errorlevel 1 goto :failed
mkdir "%DIR%\bin" "%DIR%\licenses"
for %%f in (Launch_Deadlock_Reflex2.cmd LICENSE THIRD_PARTY_NOTICES.md bin\DeadlockReflex2.dll bin\Reflex2Launcher.exe) do (
    copy /Y "%PROJ%\%%f" "%DIR%\%%f" >nul || goto :failed
)
copy /Y "%PROJ%\deps\imgui\LICENSE.txt" "%DIR%\licenses\Dear ImGui.txt" >nul || goto :failed
copy /Y "%PROJ%\deps\minhook\LICENSE.txt" "%DIR%\licenses\MinHook.txt" >nul || goto :failed
copy /Y "%PROJ%\deps\ngx-sdk\license.txt" "%DIR%\licenses\NVIDIA RTX SDKs.txt" >nul || goto :failed

dir /S /B "%DIR%\nvngx*.dll" >nul 2>nul && (
    echo ERROR: NVIDIA's runtime is in the folder package. It must not be passed on, take it out.
    rmdir /S /Q "%DIR%"
    exit /b 1
)
rem windows' own tar, the one from git cannot write zip files
"%SystemRoot%\System32\tar.exe" -a -c -f "%DIR%.zip" -C "%PROJ%\release" "%NAME%"
if errorlevel 1 goto :failed
rmdir /S /Q "%DIR%"
echo.
echo DONE: %DIR%.zip
certutil -hashfile "%DIR%.zip" SHA256 | findstr /v ":"
exit /b 0

:usage
echo Usage: package.cmd 1.0.0
exit /b 1

:failed
echo ERROR: The download could not be packed.
exit /b 1
