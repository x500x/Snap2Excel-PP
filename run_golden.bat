@echo off
rem Golden test: compare the CLI output against a reference XLSX, cell by cell.
rem Usage: run_golden.bat <image> <reference.xlsx>
cd /d "%~dp0"
if "%~1"=="" goto usage
if "%~2"=="" goto usage
if not exist out mkdir out
build\Snap2Excel-PP-cli.exe "%~1" --models models --out out\cpp.xlsx
python tools\compare_xlsx.py "%~2" out\cpp.xlsx
echo EXITCODE=%errorlevel%
exit /b
:usage
echo Usage: run_golden.bat ^<image^> ^<reference.xlsx^>
exit /b 2
