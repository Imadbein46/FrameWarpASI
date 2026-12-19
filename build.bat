@echo off
rem Builds build\FrameWarp.asi (x64). Needs Visual Studio 2022+ with "Desktop development with C++",
rem and Git for Windows with Git LFS. Third-party code is fetched into deps\ on first run.
setlocal
cd /d "%~dp0"

git lfs version >nul 2>nul || (echo Git with Git LFS is required. & exit /b 1)
if not exist deps\minhook\include\MinHook.h (
    git clone -q --depth 1 --branch v1.3.3 https://github.com/TsudaKageyu/minhook.git deps\minhook || exit /b 1
)
if not exist deps\imgui\imgui.h (
    git clone -q --depth 1 --branch v1.91.5 https://github.com/ocornut/imgui.git deps\imgui || exit /b 1
)
if not exist deps\Streamline\external\ngx-sdk\include\nvsdk_ngx.h (
    git clone -q --depth 1 --branch v2.12.0 --filter=blob:none --sparse -c core.longpaths=true https://github.com/NVIDIA-RTX/Streamline.git deps\Streamline || exit /b 1
    git -C deps\Streamline sparse-checkout set external/ngx-sdk || exit /b 1
    git -C deps\Streamline lfs pull --include="external/ngx-sdk/lib/Windows_x86_64/*" || exit /b 1
)

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (echo Visual Studio was not found. & exit /b 1)
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo The C++ tools were not found. & exit /b 1)
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build\obj mkdir build\obj

set "NGX=deps\Streamline\external\ngx-sdk"
set "M=deps\minhook\src"
set "I=deps\imgui"
cl /nologo /std:c++20 /O2 /EHsc /MD /LD /W3 /permissive- /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR /DNDEBUG /Zi /Fd:build\obj\ ^
  /I src /I deps\minhook\include /I %I% /I %I%\backends /I "%NGX%\include" ^
  src\plugin.cpp src\compositor.cpp src\mouse.cpp src\latewarp.cpp ^
  %I%\imgui.cpp %I%\imgui_draw.cpp %I%\imgui_tables.cpp %I%\imgui_widgets.cpp %I%\backends\imgui_impl_dx12.cpp ^
  %M%\buffer.c %M%\hook.c %M%\trampoline.c %M%\hde\hde64.c ^
  /Fo:build\obj\ /Fe:build\FrameWarp.asi /link /NOLOGO /IMPLIB:build\obj\FrameWarp.lib /DEBUG /OPT:REF /OPT:ICF /PDB:build\FrameWarp.pdb ^
  "%NGX%\lib\Windows_x86_64\nvsdk_ngx_d.lib" d3d11.lib d3d12.lib dxgi.lib dxguid.lib d3dcompiler.lib user32.lib advapi32.lib version.lib bcrypt.lib || exit /b 1
copy /y FrameWarp.ini build\ >nul
echo.
echo Built %~dp0build\FrameWarp.asi

