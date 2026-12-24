@echo off
setlocal
pushd "%~dp0..\.." || exit /b 1
chcp 65001 >nul
python -B -X utf8 "app\tests\main.py" once
set "result=%errorlevel%"
popd
if not defined TEST_TIERS_NO_PAUSE pause
exit /b %result%
