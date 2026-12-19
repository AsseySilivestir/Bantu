@echo off
rem Qwen Chat (Bantu) - chat with a local GGUF model on this PC.
rem The program asks for the model path (drag a .gguf file into the window), and remembers it.
chcp 65001 >nul
title Qwen Chat (Bantu)
cd /d "%~dp0"
rem Direct path: drag a .gguf file onto this file, or run:  Qwen-Chat.bat "D:\models\qwen2.5-7b-instruct-q4_k_m.gguf"
if not "%~1"=="" set "BTEXT_MODEL=%~1"
if not defined BTEXT_MODE set "BTEXT_MODE=auto"
rem first run only: fetch the small default model if no model has been chosen yet
if not defined BTEXT_MODEL if not exist "%~dp0lastmodel.txt" if not exist "%~dp0models\qwen2.5-0.5b-instruct-q4_0.gguf" (
  echo No model yet. Downloading the small default model ^(about 400 MB^)...
  call "%~dp0download-model.bat"
)
"%~dp0bantu.exe" run "%~dp0btext\app.b" --quiet
echo.
pause
