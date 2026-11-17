@echo off
rem Tama-emu32 installer: double-click this file, pick the board's COM port, and it does the rest.
cd /d "%~dp0"
where py >nul 2>nul
if %errorlevel%==0 (
  py -3 install.py %*
) else (
  where python >nul 2>nul
  if %errorlevel%==0 (
    python install.py %*
  ) else (
    echo Python 3 is not installed. Get it from https://www.python.org/downloads/ and tick "Add python.exe to PATH".
  )
)
echo.
pause
