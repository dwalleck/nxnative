@echo off
setlocal
rem Run from the external ARM64 Native Tools build directory after build_host.cmd.
if /i not "%VSCMD_ARG_TGT_ARCH%"=="arm64" (echo Requires an ARM64 Native Tools prompt. 1>&2 & exit /b 1)
set "src=%~dp0"
for %%D in ("%src%..\..") do set "dm=%%~fD"
cl /nologo /std:c11 /O2 /W4 /WX /I "%dm%\third_party\vulkan-headers\include" /I "%dm%\third_party\dav1d\include" ^
    /DM4_GENERIC_WRITEBACK_SMOKE_HOST /c /Fo:m4_generic_writeback_host.obj "%src%m4_generic_writeback_smoke.c" || exit /b 1
cl /nologo /std:c11 /O2 /W4 /WX /I "%dm%\third_party\vulkan-headers\include" ^
    /Fe:m4_generic_writeback_smoke.exe "%src%m4_generic_writeback_smoke.c" m4_generic_writeback_host.obj ^
    m2_loader.obj m3_services.obj m3_ipc.obj m3_audio.obj m3_opus.obj m3_save.obj m3_save_store.obj m3_socket.obj ^
    m3_video.obj m3_av1.obj m4_display.obj m4_window.obj m4_replay_device.obj m4_overlay.obj m4_shader.obj ^
    m4_pipeline.obj m4_guest_resources.obj m4_guest_draw.obj m4_phase.obj m4_draw.obj nvn_tex.obj nvn_deswizzle.obj m2_gate.obj ^
    /link MinCore.lib User32.lib winsqlite3.lib
