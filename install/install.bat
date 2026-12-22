@echo off
setlocal
rem NieR Remastered installer. Usage: install.bat ["path\to\NieR Automata folder"]
rem Copies the mod next to NieRAutomata.exe and backs up any d3d11/dxgi/dxvk.conf already there.
set "SRC=%~dp0"
set "FAILED="
set "GAME=%~1"
if "%GAME%"=="" set "GAME=C:\Program Files (x86)\Steam\steamapps\common\NieRAutomata"
if not exist "%GAME%\NieRAutomata.exe" (
  echo NieRAutomata.exe was not found in:
  echo   "%GAME%"
  set /p "GAME=Paste the game folder (the one with NieRAutomata.exe): "
)
rem "Copy as path" puts quotes around the path
set "GAME=%GAME:"=%"
if not exist "%GAME%\NieRAutomata.exe" (
  echo NieRAutomata.exe not found, nothing was installed.
  pause
  exit /b 1
)
if not exist "%GAME%\nier_remastered_backup" (
  mkdir "%GAME%\nier_remastered_backup"
  for %%F in (d3d11.dll dxgi.dll dxvk.conf nvngx_dlss.dll) do (
    if exist "%GAME%\%%F" copy /y "%GAME%\%%F" "%GAME%\nier_remastered_backup\" >nul || set "FAILED=1"
  )
)
if defined FAILED (
  rmdir /s /q "%GAME%\nier_remastered_backup"
  echo Your old files could not be backed up, nothing was installed. Close the game and run install.bat again.
  pause
  exit /b 1
)
for %%F in (d3d11.dll dxgi.dll dxvk.conf nvngx_dlss.dll) do copy /y "%SRC%%%F" "%GAME%\" >nul || set "FAILED=1"
if defined FAILED (
  echo NOT installed: some files could not be copied. Close the game, extract the whole zip, then run install.bat again.
  pause
  exit /b 1
)
echo NieR Remastered installed into %GAME%
echo In game: set Anti-Aliasing to Off, then press Page Up for the mod menu.
pause
