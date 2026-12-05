@echo off
rem Golden test: C++ output vs. the reference xlsx.
cd /d <redacted-path>
build\table_rec.exe "<redacted-path>" --models models --out out\cpp.xlsx
python tools\compare_xlsx.py "<redacted-path>" out\cpp.xlsx
echo EXITCODE=%errorlevel%
