@echo off
if /I not "%YYPLATFORM_name%"=="Android" exit /b 0
powershell.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -File "%~dp0post_build_step.ps1"
exit /b %ERRORLEVEL%
