@echo off
rem Builds the gun plugin, the launcher and the installer into out\
rem Needs Visual Studio 2019/2022 (or Build Tools) with the C++ workload.
setlocal
cd /d "%~dp0"
where cl >nul 2>nul && goto have_cl
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if defined VSDIR call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
:have_cl
where cl >nul 2>nul || (echo Visual Studio C++ tools not found & exit /b 1)
if not exist out mkdir out
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /LD /Iinclude src\hotd_gun.cpp /Fo:out\ /Fe:out\hotd_gun.dll /link user32.lib gdi32.lib || exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 src\launcher.cpp /Fo:out\ /Fe:"out\HOTD Scarlet Dawn VR.exe" /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib advapi32.lib ole32.lib oleaut32.lib wbemuuid.lib || exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 src\setup.cpp /Fo:out\ /Fe:"out\Install HOTD VR.exe" /link /SUBSYSTEM:WINDOWS || exit /b 1
echo build ok
