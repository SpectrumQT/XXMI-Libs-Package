@echo off
setlocal
if "%~1"=="" exit /b 2
call "%~dp0..\common\msvc.bat" || exit /b 1
set "bin=%~f1"
set "cases=%bin%\cases"
set "dll=%~dp0..\..\..\x64\Release\d3d11.dll"
if defined XXMI_HARNESS_RELEASE set "dll=%XXMI_HARNESS_RELEASE%\d3d11.dll"
set "PYTHONDONTWRITEBYTECODE=1"
call "%~dp0build.bat" "%bin%" || exit /b 1
python "%~dp0fingerprint_cases.py" --output "%cases%" --spirv-fixtures "%~dp0..\..\..\testdata\shader-fingerprints" --exe "%bin%\harness.exe" --dll "%dll%" || exit /b 1
call "%~dp0check_features.bat" "%cases%" "%bin%" || exit /b 1
python "%~dp0..\cpu\dx11\check_shader_records.py" || exit /b 1
python "%~dp0check_fingerprint_rules.py" "%bin%\harness.exe" "%dll%" "%bin%\features.exe" "%cases%" || exit /b 1
python "%~dp0check_fingerprint_regex.py" "%bin%\harness.exe" "%dll%" "%bin%\features.exe" "%cases%"
exit /b %errorlevel%
