@echo off
setlocal
rem build.cmd        builds bin\deadlockreflex2.dll and bin\reflex2launcher.exe
rem build.cmd tests  builds tests\unit_tests.exe
for %%i in ("%~dp0.") do set "PROJ=%%~fi"
set "BIN=%PROJ%\bin"
set "OBJ=%PROJ%\build_obj"
if /i "%~1"=="tests" set "OBJ=%PROJ%\build_obj\tests"

for %%f in (imgui\imgui.h minhook\include\MinHook.h ngx-sdk\include\nvsdk_ngx.h ngx-sdk\lib\Windows_x86_64\nvsdk_ngx_d.lib) do if not exist "%PROJ%\deps\%%f" (
    echo ERROR: deps\%%f is missing. Run get_deps.cmd first.
    exit /b 1
)

rem any visual studio or build tools with the c++ x64 compiler will do
if "%VSCMD_ARG_TGT_ARCH%"=="x64" goto :compile
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
set "VSDIR="
for /f "usebackq delims=" %%i in (`vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo ERROR: No Visual Studio with the "Desktop development with C++" workload was found.
    exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
    echo ERROR: Failed to initialize Visual Studio 64-bit environment.
    exit /b 1
)

:compile
if not exist "%BIN%" mkdir "%BIN%"
if not exist "%OBJ%" mkdir "%OBJ%"

rem own code is compiled at warning level 4, third-party code (deps\) without warnings
rem _DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR: without it, std::mutex crashes on pcs whose visual c++ runtime is older than 14.40
set COMMON=/nologo /MP /O2 /EHsc /std:c++20 /MD /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR
rem the mod has no asserts: nobody sees their dialog behind a game, and they would put the folder names of this pc into the dll
if /i not "%~1"=="tests" set COMMON=%COMMON% /DNDEBUG
set OWN=%COMMON% /W4 /external:W0 /I"%PROJ%\src" /external:I"%PROJ%\deps\ngx-sdk\include" /external:I"%PROJ%\deps\minhook\include" /external:I"%PROJ%\deps\imgui" /external:I"%PROJ%\deps\imgui\backends"
set DEPS="%OBJ%\buffer.obj" "%OBJ%\hook.obj" "%OBJ%\trampoline.obj" "%OBJ%\hde64.obj" ^
  "%OBJ%\imgui.obj" "%OBJ%\imgui_draw.obj" "%OBJ%\imgui_tables.obj" "%OBJ%\imgui_widgets.obj" "%OBJ%\imgui_impl_win32.obj" "%OBJ%\imgui_impl_dx11.obj"
set LIBS="%PROJ%\deps\ngx-sdk\lib\Windows_x86_64\nvsdk_ngx_d.lib" d3d11.lib dxgi.lib d3dcompiler.lib user32.lib advapi32.lib

echo Building MinHook and Dear ImGui ...
cl %COMMON% /W0 /c /I"%PROJ%\deps\minhook\include" /I"%PROJ%\deps\imgui" ^
  "%PROJ%\deps\minhook\src\buffer.c" ^
  "%PROJ%\deps\minhook\src\hook.c" ^
  "%PROJ%\deps\minhook\src\trampoline.c" ^
  "%PROJ%\deps\minhook\src\hde\hde64.c" ^
  "%PROJ%\deps\imgui\imgui.cpp" ^
  "%PROJ%\deps\imgui\imgui_draw.cpp" ^
  "%PROJ%\deps\imgui\imgui_tables.cpp" ^
  "%PROJ%\deps\imgui\imgui_widgets.cpp" ^
  "%PROJ%\deps\imgui\backends\imgui_impl_win32.cpp" ^
  "%PROJ%\deps\imgui\backends\imgui_impl_dx11.cpp" ^
  /Fo:"%OBJ%\\"
if errorlevel 1 exit /b 1
if /i "%~1"=="tests" goto :tests

echo Building DeadlockReflex2.dll ...
cl %OWN% /LD ^
  "%PROJ%\src\config.cpp" ^
  "%PROJ%\src\raw_input.cpp" ^
  "%PROJ%\src\latewarp_dx11.cpp" ^
  "%PROJ%\src\ui_overlay.cpp" ^
  "%PROJ%\src\verify_harness.cpp" ^
  "%PROJ%\src\d3d11_hooks.cpp" ^
  "%PROJ%\src\dllmain.cpp" ^
  %DEPS% /Fo:"%OBJ%\\" /Fe:"%BIN%\DeadlockReflex2.dll" /link %LIBS%
if errorlevel 1 exit /b 1

echo Building Reflex2Launcher.exe ...
cl %OWN% ^
  "%PROJ%\src\config.cpp" ^
  "%PROJ%\src\launch_options.cpp" ^
  "%PROJ%\src\launcher.cpp" ^
  /Fo:"%OBJ%\\" /Fe:"%BIN%\Reflex2Launcher.exe" /link advapi32.lib user32.lib
if errorlevel 1 exit /b 1

if exist "%PROJ%\runtime\nvngx_latewarp.dll" copy /Y "%PROJ%\runtime\nvngx_latewarp.dll" "%BIN%\nvngx_latewarp.dll" >nul
if not exist "%BIN%\nvngx_latewarp.dll" (
    echo NOTE: NVIDIA's nvngx_latewarp.dll is not part of this project. Put it into the folder runtime, see README.md.
)
echo BUILD SUCCEEDED: %BIN%
exit /b 0

:tests
echo Building unit_tests.exe ...
rem the tests run the real launcher too, as launcherMain
cl %OWN% /Dwmain=launcherMain ^
  "%PROJ%\src\config.cpp" ^
  "%PROJ%\src\launch_options.cpp" ^
  "%PROJ%\src\launcher.cpp" ^
  "%PROJ%\src\raw_input.cpp" ^
  "%PROJ%\src\latewarp_dx11.cpp" ^
  "%PROJ%\src\ui_overlay.cpp" ^
  "%PROJ%\tests\unit_tests.cpp" ^
  %DEPS% /Fo:"%OBJ%\\" /Fe:"%PROJ%\tests\unit_tests.exe" /link %LIBS%
exit /b %errorlevel%
