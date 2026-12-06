@echo off
if /i "%~1"=="--cleanup" goto :cleanup

setlocal
title Snap2Excel-PP Uninstaller

rem This script sits in the application directory, so %~dp0 is that directory.
set "APPDIR=%~dp0"
if "%APPDIR:~-1%"=="\" set "APPDIR=%APPDIR:~0,-1%"
set "REGKEY=HKCU\Software\PPTableOCR"
set "CACHEDIR=%LOCALAPPDATA%\PPTableOCR"

echo This will uninstall Snap2Excel-PP:
echo   - Stop any running Snap2Excel-PP process
echo   - Delete registry key %REGKEY% (cloud token and other settings)
echo   - Delete user cache %CACHEDIR%
echo   - Delete program directory %APPDIR%
echo.
choice /C YN /N /M "Uninstall now? [Y/N] "
if errorlevel 2 (
  echo Cancelled.
  pause
  exit /b 0
)

rem 1) Stop running processes (locked exe/dll files cannot be deleted).
taskkill /IM Snap2Excel-PP.exe /F >nul 2>&1
taskkill /IM Snap2Excel-PP-cli.exe /F >nul 2>&1

rem 2) Remove per-user registry settings (cloud token and the like).
reg delete "%REGKEY%" /f >nul 2>&1
if errorlevel 1 (echo [i] Registry key not found or already removed.) else (echo [OK] Removed registry settings.)

rem 3) Remove the per-user model cache if present.
if exist "%CACHEDIR%" rmdir /s /q "%CACHEDIR%" >nul 2>&1

rem 4) The program directory contains this script, so delete it from a TEMP copy
rem    after the parent process has exited and released the directory.
copy /y "%~f0" "%TEMP%\snap2excel_uninstall.cmd" >nul
cd /d "%TEMP%"
start "" /min cmd /c ""%TEMP%\snap2excel_uninstall.cmd" --cleanup "%APPDIR%""

echo.
echo Uninstall complete. The program directory will be removed in a few seconds.
exit /b 0

:cleanup
rem --cleanup phase: wait for the parent to exit, then remove the whole directory.
setlocal
set "TARGET=%~2"
if "%TARGET:~-1%"=="\" set "TARGET=%TARGET:~0,-1%"
ping -n 3 127.0.0.1 >nul
set /a TRIES=0
:retry
rmdir /s /q "%TARGET%" >nul 2>&1
if not exist "%TARGET%" goto :done
set /a TRIES+=1
if %TRIES% geq 30 goto :done
ping -n 2 127.0.0.1 >nul
goto :retry
:done
del "%~f0" >nul 2>&1
exit /b 0
