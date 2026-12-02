@echo off
setlocal EnableExtensions EnableDelayedExpansion
cd /d "%~dp0"

where cl.exe >nul 2>nul
if errorlevel 1 (
  set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
  if not exist "!VSWHERE!" (
    echo Microsoft C++ Build Tools were not found.
    echo Install Visual Studio Build Tools with Desktop development with C++.
    exit /b 1
  )

  set "VSINSTALL="
  for /f "usebackq tokens=*" %%I in (`"!VSWHERE!" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%I"
  if not defined VSINSTALL (
    echo The Visual Studio x64 C++ toolchain was not found.
    exit /b 1
  )
  call "!VSINSTALL!\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64
  if errorlevel 1 exit /b 1
)

if not exist "build" mkdir "build"

rem Optional profiling build: set TRACY_DIR to a Tracy source tree (e.g. 0.15.0)
rem to add Tracy zones for the flush hook and export phases. Test builds only.
set "TRACY_FLAGS="
set "TRACY_SRC="
if defined TRACY_DIR (
  set "TRACY_FLAGS=/DD2FIX_TRACY /DTRACY_ENABLE /DTRACY_ON_DEMAND /I"%TRACY_DIR%\public""
  set "TRACY_SRC="%TRACY_DIR%\public\TracyClient.cpp""
  echo Tracy profiling build from %TRACY_DIR%
)

cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /LD /DUNICODE /D_UNICODE %TRACY_FLAGS% ^
  /Fo:"build\\" ^
  "d2_high_fps_fix.cpp" %TRACY_SRC% ^
  /link /OUT:"build\Dishonored2HighFPSFix.asi" bcrypt.lib user32.lib gdi32.lib ws2_32.lib dbghelp.lib advapi32.lib

if errorlevel 1 (
  echo.
  echo Build failed.
  exit /b 1
)

cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ^
  /Fo:"build\asi-load-test.obj" ^
  "asi-load-test.cpp" ^
  /link /OUT:"build\asi-load-test.exe"

if errorlevel 1 (
  echo.
  echo ASI load-test build failed.
  exit /b 1
)

if not exist "build\layout-host" mkdir "build\layout-host"
copy /Y "build\asi-load-test.exe" "build\layout-host\Dishonored2.exe" >nul
if errorlevel 1 (
  echo.
  echo Layout-host test staging failed.
  exit /b 1
)

cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ^
  /Fo:"build\asi-loader-test.obj" ^
  "asi-loader-test.cpp" ^
  /link /OUT:"build\asi-loader-test.exe" dinput8.lib dxguid.lib

if errorlevel 1 (
  echo.
  echo External ASI loader integration-test build failed.
  exit /b 1
)

cl.exe /nologo /std:c++17 /O2 /EHsc /W4 ^
  /Fo:"build\\joint-pose-test.obj" ^
  "joint-pose-test.cpp" ^
  /link /OUT:"build\joint-pose-test.exe"

if errorlevel 1 (
  echo.
  echo Joint-pose interpolation test build failed.
  exit /b 1
)

"build\joint-pose-test.exe"
if errorlevel 1 (
  echo.
  echo Joint-pose interpolation tests failed.
  exit /b 1
)

if not exist "build\camera-prediction-test" mkdir "build\camera-prediction-test"
cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ^
  /Fo:"build\camera-prediction-test.obj" ^
  "camera-prediction-test.cpp" ^
  /link /OUT:"build\camera-prediction-test\camera-prediction-test.exe" bcrypt.lib user32.lib gdi32.lib

if errorlevel 1 (
  echo.
  echo Camera-prediction test build failed.
  exit /b 1
)

"build\camera-prediction-test\camera-prediction-test.exe"
if errorlevel 1 (
  echo.
  echo Camera-prediction and slow-motion tests failed.
  exit /b 1
)

if not exist "build\stale-pointer-test" mkdir "build\stale-pointer-test"
cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ^
  /Fo:"build\stale-pointer-test.obj" ^
  "stale-pointer-test.cpp" ^
  /link /OUT:"build\stale-pointer-test\stale-pointer-test.exe" bcrypt.lib user32.lib gdi32.lib

if errorlevel 1 (
  echo.
  echo Stale-pointer test build failed.
  exit /b 1
)

"build\stale-pointer-test\stale-pointer-test.exe"
if errorlevel 1 (
  echo.
  echo Stale-pointer tests failed.
  exit /b 1
)

if not exist "build\frame-cap-test" mkdir "build\frame-cap-test"
cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ^
  /Fo:"build\frame-cap-test.obj" ^
  "frame-cap-test.cpp" ^
  /link /OUT:"build\frame-cap-test\frame-cap-test.exe" bcrypt.lib user32.lib gdi32.lib

if errorlevel 1 (
  echo.
  echo Frame-cap test build failed.
  exit /b 1
)

"build\frame-cap-test\frame-cap-test.exe"
if errorlevel 1 (
  echo.
  echo Frame-cap tests failed.
  exit /b 1
)

if not exist "build\layout-profile-test" mkdir "build\layout-profile-test"
cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /DUNICODE /D_UNICODE ^
  /Fo:"build\layout-profile-test.obj" ^
  "layout-profile-test.cpp" ^
  /link /OUT:"build\layout-profile-test\layout-profile-test.exe" bcrypt.lib user32.lib gdi32.lib

if errorlevel 1 (
  echo.
  echo Layout-profile test build failed.
  exit /b 1
)

rem Optional: validate the real executables when their local paths are set.
if defined D2_GOG_EXE (
  "build\layout-profile-test\layout-profile-test.exe" "%D2_GOG_EXE%" "GOG 1.77.9.0"
  if errorlevel 1 (
    echo.
    echo GOG layout-profile test failed.
    exit /b 1
  )
)
if defined D2_STEAM_EXE (
  "build\layout-profile-test\layout-profile-test.exe" "%D2_STEAM_EXE%" "Steam 1.77.9.0"
  if errorlevel 1 (
    echo.
    echo Steam layout-profile test failed.
    exit /b 1
  )
)

"build\asi-load-test.exe" "build\Dishonored2HighFPSFix.asi"
if errorlevel 1 (
  echo.
  echo ASI load test failed.
  exit /b 1
)

"build\layout-host\Dishonored2.exe" "build\Dishonored2HighFPSFix.asi" --layout-host
if errorlevel 1 (
  echo.
  echo Executable-layout fail-closed test failed.
  exit /b 1
)

echo.
echo Built and load-tested: %CD%\build\Dishonored2HighFPSFix.asi
echo Built: %CD%\build\asi-load-test.exe
echo Built: %CD%\build\asi-loader-test.exe
echo Built and passed: %CD%\build\joint-pose-test.exe
echo Built and passed: %CD%\build\camera-prediction-test\camera-prediction-test.exe
echo Built: %CD%\build\layout-profile-test\layout-profile-test.exe
endlocal
