@echo off
rem usage: build.bat [fm / dev]   (no argument builds fm)
rem   fm   release bin\fm.exe: the running fm notices the new exe and restarts itself once its window is hidden
rem   dev  dev build bin\dev\fm.exe: test with bin\dev\fm.exe --demo, leaves the running fm alone
setlocal
for %%i in ("%~dp0..\..") do set "ROOT=%%~fi\"
rem find the newest Visual Studio (any edition, including previews/Build Tools) that has the C++ tools
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -prerelease -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio with C++ tools not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist "%ROOT%bin\dev" mkdir "%ROOT%bin\dev"
if not exist "%ROOT%obj" mkdir "%ROOT%obj"
set CF=/nologo /std:c++20 /utf-8 /O2 /EHsc /W3 /MT /DUNICODE /D_UNICODE /Fo"%ROOT%obj\\"
set FMLIBS=user32.lib gdi32.lib shell32.lib shlwapi.lib comctl32.lib dwmapi.lib ole32.lib oleaut32.lib uxtheme.lib advapi32.lib uuid.lib msimg32.lib propsys.lib
set T=%1

if "%T%"=="" goto fm
if /i "%T%"=="fm" goto fm
if /i "%T%"=="dev" goto dev
echo usage: build.bat [fm^|dev]
exit /b 1

:dev
set "FMOBJ=fm-dev.exe"
set "FMDEST=dev\fm.exe"
goto compile

:fm
set "FMOBJ=fm.exe"
set "FMDEST=fm.exe"

:compile
rc /nologo /i "%ROOT%app\assets" /fo "%ROOT%obj\fm.res" "%ROOT%app\assets\fm.rc" || exit /b 1
cl %CF% "%ROOT%app\src\fm.cpp" "%ROOT%obj\fm.res" /Fe"%ROOT%obj\%FMOBJ%" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED %FMLIBS% || exit /b 1
call :place "%ROOT%obj\%FMOBJ%" "%ROOT%bin\%FMDEST%" || exit /b 1
exit /b 0

rem :place <new file> <destination>
rem A running exe cannot be overwritten but can be renamed: rename the old file out of the way, then move the new one in. A failed compile never gets here, so the old file stays intact.
rem Delete *.old-*.exe left from earlier builds; ones still running cannot be deleted and are retried next time.
:place
del /q "%~dpn2.old-*%~x2" >nul 2>nul
if exist "%~2" ren "%~2" "%~n2.old-%RANDOM%%~x2" || exit /b 1
move /y "%~1" "%~2" >nul || exit /b 1
exit /b 0
