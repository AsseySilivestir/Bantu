@echo off
rem Qwen Chat (Bantu) - chat with Qwen2.5-0.5B-Instruct, running locally on this PC.
chcp 65001 >nul
title Qwen Chat (Bantu)
cd /d "%~dp0"
set "BTEXT_MODEL=%~dp0models\qwen2.5-0.5b-instruct-q4_0.gguf"
if not defined BTEXT_MODE set "BTEXT_MODE=resident"
if not exist "%BTEXT_MODEL%" (
  echo The model file is missing. Downloading it now ^(about 400 MB^)...
  call "%~dp0download-model.bat"
)
if not exist "%BTEXT_MODEL%" (
  echo.
  echo Could not download the model. Check your internet connection and run this again.
  pause
  exit /b 1
)
"%~dp0bantu.exe" run "%~dp0btext\app.b" --quiet
echo.
pause
