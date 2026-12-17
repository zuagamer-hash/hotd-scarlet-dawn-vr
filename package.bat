@echo off
rem Builds everything and makes the release:
rem   dist\HOTD Scarlet Dawn VR\        (ready-to-use folder)
rem   dist\HOTD_Scarlet_Dawn_VR.zip     (the download)
rem UEVR is not stored in git: put praydog's UEVR files in third_party\UEVR\ first
rem (see third_party\README.md).
setlocal
cd /d "%~dp0"
call "%~dp0build.bat" || exit /b 1
set "U=third_party\UEVR"
for %%f in (UEVRInjector.exe UEVRBackend.dll openvr_api.dll openxr_loader.dll) do (
  if not exist "%U%\%%f" (echo missing %U%\%%f - see third_party\README.md & exit /b 1)
)
set "D=dist\HOTD Scarlet Dawn VR"
if exist dist rmdir /s /q dist
mkdir "%D%\files\UEVR" "%D%\files\profile\plugins" "%D%\files\jconfig" "%D%\Game" "%D%\licenses" || exit /b 1
copy /y "out\Install HOTD VR.exe" "%D%\" >nul
copy /y "out\HOTD Scarlet Dawn VR.exe" "%D%\" >nul
copy /y docs\README_RELEASE.txt "%D%\README.txt" >nul
copy /y docs\GAME_FOLDER.txt "%D%\Game\PUT YOUR GAME FOLDER HERE.txt" >nul
for %%f in (UEVRInjector.exe UEVRInjector.dll.config UEVRBackend.dll UEVRPluginNullifier.dll LuaVR.dll openvr_api.dll openxr_loader.dll revision.txt) do (
  if exist "%U%\%%f" copy /y "%U%\%%f" "%D%\files\UEVR\" >nul
)
copy /y profile\*.json "%D%\files\profile\" >nul
copy /y profile\config.txt "%D%\files\profile\" >nul
copy /y profile\plugins\hotd_gun.ini "%D%\files\profile\plugins\" >nul
copy /y out\hotd_gun.dll "%D%\files\profile\plugins\" >nul
copy /y jconfig\*.bin "%D%\files\jconfig\" >nul
copy /y LICENSE "%D%\licenses\LICENSE.txt" >nul
copy /y third_party\LICENSES.txt "%D%\licenses\THIRD_PARTY.txt" >nul
attrib -R "%D%\files\profile\*.json"
powershell -NoProfile -Command "Compress-Archive -Path 'dist\HOTD Scarlet Dawn VR' -DestinationPath 'dist\HOTD_Scarlet_Dawn_VR.zip' -Force" || exit /b 1
echo.
echo release: %D%
echo zip:     dist\HOTD_Scarlet_Dawn_VR.zip
