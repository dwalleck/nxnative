@echo off
rem Builds n1x_probe.exe for native ARM64 from an ordinary command prompt: build_probe.cmd <out dir>
setlocal
if "%~1"=="" exit /b 2
set "src=%~dp0"
set "out=%~f1"
if not exist "%out%" mkdir "%out%" || exit /b 1
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsarm64.bat" >nul || exit /b 1
cd /d "%out%" || exit /b 1
set CL=
set _CL_=
set LINK=
set _LINK_=
cl /nologo /std:c11 /O2 /W4 /WX /I "%src%..\..\third_party\vulkan-headers\include" "%src%n1x_probe.c" /link MinCore.lib || exit /b 1
echo built %out%\n1x_probe.exe
