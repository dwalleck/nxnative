@echo off
setlocal EnableDelayedExpansion
if "%~3"=="" exit /b 2
set "mode=%~2"
if "%mode%"=="parent" (set "candidate=0") else if "%mode%"=="candidate" (set "candidate=1") else exit /b 2
set "root=%~f1"
set "out=%~f3"
set "dm=%root%\src\dm"
if not exist "%root%\new\m4_draw.obj" exit /b 2
if not exist "%out%" mkdir "%out%" || exit /b 1
cd /d "%out%" || exit /b 1
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsarm64.bat" >nul || exit /b 1
set "PATH=C:\msys64\clangarm64\bin;%PATH%"
set CL=
set _CL_=
set LINK=
set _LINK_=
glslangValidator -V --target-env vulkan1.1 --vn alias_shadow_spv -o shadow_spv.h "%~dp0shadow.frag" || exit /b 1
set "observer_cflag="
set "observer_obj="
if "%~4"=="observer" (
    set "observer_cflag=/DTICKET_REPLAY"
    set "observer_obj="%root%\new\ticket_texture.obj""
)
cl /nologo /std:c11 /O2 /Z7 /W4 /WX /DALIAS_CANDIDATE=%candidate% %observer_cflag% /I . /I "%dm%\windows\tools" /I "%dm%\third_party\vulkan-headers\include" /I "%dm%\third_party\dav1d\include" /c "%~dp0host.c" "%~dp0proof.c" || exit /b 1
set "shared="
for %%o in (m2_loader m3_services m3_ipc m3_audio m3_opus m3_save m3_save_store m3_socket m3_video m3_av1 m4_display m4_replay_device m4_overlay m4_shader m4_pipeline m4_guest_draw m4_guest_resources m4_window m4_draw m4_phase nvn_tex nvn_deswizzle m2_gate) do (
    if not exist "%root%\new\%%o.obj" exit /b 2
    set "shared=!shared! "%root%\new\%%o.obj""
)
link /nologo /INCREMENTAL:NO /OUT:alias-proof.exe host.obj proof.obj !shared! %observer_obj% MinCore.lib User32.lib winsqlite3.lib Bcrypt.lib || exit /b 1
copy /y "%root%\new\libdav1d-7.dll" libdav1d-7.dll >nul || exit /b 1
