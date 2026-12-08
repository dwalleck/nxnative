@echo off
setlocal
rem Run after build_host.cmd from the same ARM64 build scratch directory.
if /i not "%VSCMD_ARG_TGT_ARCH%"=="arm64" (echo Requires an ARM64 Native Tools prompt. 1>&2 & exit /b 1)
set "src=%~dp0"
for %%D in ("%src%..\..") do set "dm=%%~fD"
cl /nologo /std:c11 /O2 /W4 /WX /I "%dm%\third_party\vulkan-headers\include" /Fe:m4_blend_zero_smoke.exe ^
    "%src%m4_blend_zero_smoke.c" m4_shader.obj || exit /b 1
