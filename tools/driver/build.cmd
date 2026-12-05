@echo off
rem Builds tools\driver\d2fix_driver.dll with MSVC (x64). Usage: tools\driver\build.cmd
setlocal enabledelayedexpansion
for /f "usebackq tokens=*" %%I in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSINSTALL=%%I"
call "!VSINSTALL!\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul
cd /d "%~dp0"
cl.exe /nologo /std:c++17 /O2 /EHsc /W4 /LD /MT d2fix_driver.cpp /Fe:d2fix_driver.dll /link user32.lib
