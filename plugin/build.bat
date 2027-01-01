@echo off
rem Build niconi_id_checker.aux2 with Visual Studio Build Tools (x64).
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -all -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" (
    echo Visual Studio C++ Build Tools not found.
    exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1

if not exist ..\build mkdir ..\build
if not exist ..\dist mkdir ..\dist
cl /nologo /std:c++20 /utf-8 /EHsc /O2 /MT /W4 /DUNICODE /D_UNICODE /LD ^
    niconi_id_checker.cpp /Fo..\build\ /Fe..\build\niconi_id_checker.dll ^
    /link winhttp.lib user32.lib gdi32.lib shell32.lib ^
    comctl32.lib ole32.lib uxtheme.lib || exit /b 1
copy /y ..\build\niconi_id_checker.dll ..\dist\niconi_id_checker.aux2 >nul || exit /b 1
echo Created: dist\niconi_id_checker.aux2
