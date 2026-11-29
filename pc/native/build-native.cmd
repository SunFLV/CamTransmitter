@echo off
setlocal enabledelayedexpansion

rem ===========================================================================
rem  Build the native side (virtual camera DLL + vcamctl)
rem
rem  NOTE FOR EDITORS -- two traps in this file, both fixed, both easy to
rem  reintroduce:
rem
rem  1) KEEP THIS FILE PURE ASCII.
rem     cmd.exe parses a .cmd file using the console OEM codepage (936/GBK on a
rem     Chinese Windows), NOT UTF-8. A UTF-8 Chinese comment decodes into
rem     garbage there, and any multi-byte sequence whose trailing byte swallows
rem     the line break turns the next line into part of the previous command.
rem     The symptom is a pile of "'xxx' is not recognized as an internal or
rem     external command" from lines that look fine in the editor.
rem     Source files (.cpp/.h) are fine -- they get /utf-8 (see the .vcxproj).
rem     Batch files do not. Also keep CRLF line endings.
rem
rem  2) NEVER REFERENCE %ProgramFiles(x86)% FROM INSIDE A ( ) BLOCK.
rem     cmd matches parentheses at *parse* time, before the block runs, and it
rem     does not respect quotes while doing so. %ProgramFiles(x86)% expands to
rem     "C:\Program Files (x86)", whose "(x86)" closes the block right there --
rem     so the rest of the line ("\Microsoft Visual Studio\...") gets parsed as
rem     a new command and you get "\Microsoft was unexpected at this time."
rem     It fails even when the branch is never taken, because the block is
rem     parsed before anything is executed.
rem     That is why the error paths below use "goto :label" instead of
rem     parenthesised if-blocks. Do not "clean them up" into if ( ) form.
rem
rem  Why this script and not `dotnet build`:
rem    dotnet build cannot build a .vcxproj -- the MSBuild inside the .NET SDK
rem    has no C++ targets. So the native side has its own .sln and its own entry
rem    point. Two independent commands:
rem        dotnet build pc\CamTransmitter.sln     (from the repo root)
rem        pc\native\build-native.cmd             (this file)
rem
rem  Usage:
rem    build-native.cmd                  -> Release x64
rem    build-native.cmd Debug            -> Debug x64
rem    build-native.cmd Release rebuild  -> force full rebuild
rem ===========================================================================

set "CONFIG=%~1"
if "%CONFIG%"=="" set "CONFIG=Release"
set "TARGET=%~2"
if "%TARGET%"=="" set "TARGET=Build"

set "HERE=%~dp0"

rem ---------------------------------------------------------------------------
rem  Locate Visual Studio via vswhere rather than hardcoding an install path: a
rem  hardcoded one differs on machines with full VS instead of Build Tools, and
rem  the resulting error ("cannot find vcvars64.bat") is a long way from the cause.
rem ---------------------------------------------------------------------------
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" goto :got_vswhere
echo [x] vswhere.exe not found:
echo     %VSWHERE%
echo     Visual Studio is missing, or too old -- vswhere ships with VS 2017 15.2+.
exit /b 1
:got_vswhere

set "VSPATH="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"

if not "%VSPATH%"=="" goto :got_vspath
echo [x] vswhere found no Visual Studio with the C++ toolset.
echo     Needs the "Desktop development with C++" workload.
exit /b 1
:got_vspath
echo [*] Visual Studio: %VSPATH%

set "VCVARS=%VSPATH%\VC\Auxiliary\Build\vcvars64.bat"
if exist "%VCVARS%" goto :got_vcvars
echo [x] not found: %VCVARS%
exit /b 1
:got_vcvars

set "MSBUILD=%VSPATH%\MSBuild\Current\Bin\MSBuild.exe"
if exist "%MSBUILD%" goto :got_msbuild
echo [x] not found: %MSBUILD%
exit /b 1
:got_msbuild

rem ---------------------------------------------------------------------------
rem  vcvars64 sets INCLUDE/LIB/PATH and also changes the current directory.
rem  Silence its banner, then cd back.
rem ---------------------------------------------------------------------------
set "SAVED_CD=%CD%"
call "%VCVARS%" >nul 2>&1
if errorlevel 1 goto :vcvars_failed
cd /d "%SAVED_CD%"
goto :run_build

:vcvars_failed
echo [x] vcvars64.bat failed
exit /b 1

:run_build
echo [*] config: %CONFIG% ^| target: %TARGET%
echo [*] output: %HERE%bin\x64\%CONFIG%\
echo.

"%MSBUILD%" "%HERE%CamTransmitter.Native.sln" /nologo /m /v:minimal /p:Configuration=%CONFIG% /p:Platform=x64 /t:%TARGET%
set "RC=%ERRORLEVEL%"

if "%RC%"=="0" goto :build_ok
echo.
echo [x] build FAILED, exit code %RC%
exit /b %RC%

:build_ok
echo.
echo [ok] build succeeded
echo      %HERE%bin\x64\%CONFIG%\CamTransmitterVcamSource.dll
echo      %HERE%bin\x64\%CONFIG%\vcamctl.exe
echo.
echo next (admin terminal, once):
echo      %HERE%bin\x64\%CONFIG%\vcamctl.exe register
echo then (normal terminal):
echo      %HERE%bin\x64\%CONFIG%\vcamctl.exe start
exit /b 0
