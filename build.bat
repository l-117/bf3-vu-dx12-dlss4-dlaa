@echo off
setlocal EnableExtensions EnableDelayedExpansion

cd /d "%~dp0"

set "VCVARS_DIR="
if defined VS_VCVARS_DIR (
    if exist "%VS_VCVARS_DIR%\vcvars64.bat" set "VCVARS_DIR=%VS_VCVARS_DIR%"
)

if not defined VCVARS_DIR (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if exist "!VSWHERE!" (
        for /f "usebackq delims=" %%I in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
            if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS_DIR=%%I\VC\Auxiliary\Build"
        )
    )
)

if not defined VCVARS_DIR (
    for %%D in (
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build"
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build"
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build"
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build"
    ) do (
        if not defined VCVARS_DIR if exist "%%~D\vcvars64.bat" set "VCVARS_DIR=%%~D"
    )
)

if not defined VCVARS_DIR (
    echo [ERROR] Could not locate MSVC Build Tools ^(vcvars64.bat^).
    echo Install Visual Studio 2019/2022 C++ Desktop workload or set VS_VCVARS_DIR.
    exit /b 1
)

echo [INFO] Using MSVC toolchain: "%VCVARS_DIR%"
if not exist "dist" mkdir "dist"

echo [1/3] Building 64-bit Native DirectX 12 NGX DLAA Worker (dist\bf3_dlss12_worker_x64.exe)...
cmd /c ""%VCVARS_DIR%\vcvars64.bat" >nul && cl.exe /nologo /utf-8 /O2 /MT /EHsc /W3 /GS- /DWIN32_LEAN_AND_MEAN /DNOMINMAX src\bf3_dlss12_worker_x64.cpp /Fedist\bf3_dlss12_worker_x64.exe /link /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup dxgi.lib d3d12.lib advapi32.lib version.lib /INCREMENTAL:NO /OPT:REF /OPT:ICF"
if errorlevel 1 exit /b 1
del /q *.obj dist\*.exp dist\*.lib 2>nul

echo [2/3] Building 32-bit Frostbite 2 Pre-HUD Jitter + MV + DX12 DLAA Bridge (dist\dxgi.dll)...
cmd /c ""%VCVARS_DIR%\vcvarsamd64_x86.bat" >nul && cl.exe /nologo /utf-8 /O2 /MT /EHsc /Oy- /W3 /GS- /DWIN32_LEAN_AND_MEAN /DNOMINMAX src\vtable_check.c src\bf3_ssaa_dxgi.cpp /LD /Fedist\dxgi.dll /link /DEF:src\dxgi.def user32.lib gdi32.lib dxguid.lib advapi32.lib /INCREMENTAL:NO /OPT:REF /OPT:ICF"
if errorlevel 1 exit /b 1
del /q *.obj dist\*.exp dist\*.lib 2>nul

echo [3/3] Copying default configuration files to dist\...
copy /y "config\bf3_ssaa.ini" "dist\bf3_ssaa.ini" >nul
copy /y "config\user.cfg" "dist\user.cfg" >nul

echo [OK] Build succeeded: dist\dxgi.dll + dist\bf3_dlss12_worker_x64.exe
exit /b 0
