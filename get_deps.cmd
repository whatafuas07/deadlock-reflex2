@echo off
setlocal
rem downloads the exact library versions this project is built with into deps\ (needs git for windows)
set "DEPS=%~dp0deps"
set "NGX_LIB=external/ngx-sdk/lib/Windows_x86_64/nvsdk_ngx_d.lib"
set "NGX_LIB_SHA256=bc43df9ec032004fde681d3e3afd01cde239e03a0125b822e88674c84287f99c"

git lfs version >nul 2>nul
if errorlevel 1 (
    echo ERROR: Git with Git LFS is needed, see https://git-scm.com/download/win
    exit /b 1
)

echo Dear ImGui 1.91.5 (MIT License) ...
call :fetch "%DEPS%\imgui" https://github.com/ocornut/imgui.git f401021d5a5d56fe2304056c391e78f81c8d4b8f
if errorlevel 1 exit /b 1

echo MinHook (BSD 2-Clause License) ...
call :fetch "%DEPS%\minhook" https://github.com/TsudaKageyu/minhook.git 6c159f4e551edaff1bc00b4dd267fa53bfabca74
if errorlevel 1 exit /b 1

echo NVIDIA NGX SDK, headers and import library from NVIDIA's Streamline repository ...
echo   Using it means that you accept the NVIDIA RTX SDKs License: deps\ngx-sdk\license.txt
rem only the ngx-sdk folder is downloaded. the library is stored in git lfs and fetched by itself
set GIT_LFS_SKIP_SMUDGE=1
git init -q "%DEPS%\streamline"
git -C "%DEPS%\streamline" sparse-checkout set --no-cone /external/ngx-sdk/
if errorlevel 1 exit /b 1
call :fetch "%DEPS%\streamline" https://github.com/NVIDIA-RTX/Streamline.git 625db07d4bca5abc67d781c42af7e7fb0761f1b6 "--filter=blob:none"
if errorlevel 1 exit /b 1
git -C "%DEPS%\streamline" lfs pull --include %NGX_LIB% origin
if errorlevel 1 exit /b 1
xcopy /E /I /Y /Q "%DEPS%\streamline\external\ngx-sdk" "%DEPS%\ngx-sdk" >nul
certutil -hashfile "%DEPS%\ngx-sdk\lib\Windows_x86_64\nvsdk_ngx_d.lib" SHA256 | findstr /i %NGX_LIB_SHA256% >nul
if errorlevel 1 (
    echo ERROR: deps\ngx-sdk\lib\Windows_x86_64\nvsdk_ngx_d.lib is not the expected file.
    exit /b 1
)

if not exist "%~dp0runtime" mkdir "%~dp0runtime"
echo DONE. Now put NVIDIA's nvngx_latewarp.dll into the folder runtime (see README.md), then run build.cmd
exit /b 0

rem :fetch folder url commit [option]
:fetch
git init -q %1 && git -C %1 remote remove origin >nul 2>nul
git -C %1 remote add origin %2 && git -C %1 fetch -q --depth 1 %4 origin %3 && git -C %1 -c advice.detachedHead=false checkout -q FETCH_HEAD
if errorlevel 1 (
    echo ERROR: Could not download %2
    exit /b 1
)
exit /b 0
