@echo off
setlocal
rem NieR Remastered uninstaller. Usage: uninstall.bat ["path\to\NieR Automata folder"]
set "GAME=%~1"
if "%GAME%"=="" set "GAME=C:\Program Files (x86)\Steam\steamapps\common\NieRAutomata"
if not exist "%GAME%\NieRAutomata.exe" set /p "GAME=Paste the game folder (the one with NieRAutomata.exe): "
rem "Copy as path" puts quotes around the path
set "GAME=%GAME:"=%"
if not exist "%GAME%\NieRAutomata.exe" (
  echo NieRAutomata.exe not found, nothing was removed.
  pause
  exit /b 1
)
rem install.bat always makes the backup folder. Without it these files may belong to another mod.
if not exist "%GAME%\nier_remastered_backup" (
  echo No nier_remastered_backup folder: the mod is already removed, or it was copied by hand. Nothing was deleted.
  echo If you copied it by hand, delete these files yourself: d3d11.dll dxgi.dll dxvk.conf nvngx_dlss.dll nier_mod.ini
  pause
  exit /b 1
)
set "FAILED="
for %%F in (d3d11.dll dxgi.dll dxvk.conf nvngx_dlss.dll nier_mod.ini) do (
  if exist "%GAME%\%%F" del /q "%GAME%\%%F"
  if exist "%GAME%\%%F" set "FAILED=1"
)
for %%F in (d3d11.dll dxgi.dll dxvk.conf nvngx_dlss.dll) do (
  if exist "%GAME%\nier_remastered_backup\%%F" copy /y "%GAME%\nier_remastered_backup\%%F" "%GAME%\" >nul || set "FAILED=1"
)
if defined FAILED (
  echo NOT finished: some files are in use. Close the game and run uninstall.bat again. Your backup is kept.
  pause
  exit /b 1
)
rmdir /s /q "%GAME%\nier_remastered_backup"
echo NieR Remastered removed from %GAME%
pause
