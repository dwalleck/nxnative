@echo off
setlocal
if "%~2"=="" exit /b 2
set "dm=%~f1\src\dm"
set "obj=%~f1\new"
set "out=%~f2"
if not exist "%obj%\m4_phase.obj" exit /b 2
if not exist "%out%\." mkdir "%out%" || exit /b 1
cd /d "%out%" || exit /b 1
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsarm64.bat" >nul || exit /b 1
set CL=
set _CL_=
set LINK=
set _LINK_=
set "glsl=C:\msys64\clangarm64\bin\glslangValidator.exe"
"%glsl%" -V -DCOUNT=2 -DARRAY_LAST=0 --vn two -o two.h "%~dp0sample.comp" || exit /b 1
"%glsl%" -V -DCOUNT=2 -DARRAY_LAST=1 --vn arraylast -o arraylast.h "%~dp0sample.comp" || exit /b 1
"%glsl%" -V -DCOUNT=4 -DARRAY_LAST=1 --vn four -o four.h "%~dp0sample.comp" || exit /b 1
cl /nologo /std:c11 /O2 /Z7 /W4 /WX /I . /I "%dm%\windows\tools" /I "%dm%\third_party\vulkan-headers\include" /Fe:handoff.exe "%~dp0proof.c" "%obj%\m4_phase.obj" "%obj%\m4_window.obj" "%obj%\m4_shader.obj" "%obj%\m4_pipeline.obj" "%obj%\m4_overlay.obj" "%obj%\nvn_tex.obj" "%obj%\nvn_deswizzle.obj" /link User32.lib || exit /b 1
