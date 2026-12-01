@echo off
rem Build RainWallpaper.exe with MSVC. Run from "x64 Native Tools Command Prompt for VS".
rem   build_windows.bat          release build
rem   build_windows.bat debug    debug build with sokol validation and the D3D11 debug layer
setlocal
cd /d "%~dp0"
if not exist build mkdir build
set FLAGS=/nologo /utf-8 /std:c11 /W3 /I third_party\sokol /I third_party\stb
if /i "%1"=="debug" (
  set FLAGS=%FLAGS% /Zi /Od /DRAIN_D3D_DEBUG
) else (
  set FLAGS=%FLAGS% /O2 /DNDEBUG
)
cl %FLAGS% src\win32_main.c src\rain_scene.c src\rain_sim.c src\sokol_impl.c /Fo:build\ /Fe:build\RainWallpaper.exe ^
  /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:src\RainWallpaper.manifest user32.lib gdi32.lib shell32.lib advapi32.lib d3d11.lib dxgi.lib dxguid.lib dwmapi.lib wtsapi32.lib
if errorlevel 1 exit /b 1
if exist build\assets rmdir /s /q build\assets
xcopy /e /i /q assets build\assets >nul
echo Built build\RainWallpaper.exe (keep the assets folder next to it)
