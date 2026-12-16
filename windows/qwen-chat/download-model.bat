@echo off
rem Downloads the model next to this script. Safe to run again: it resumes a partial download.
setlocal
cd /d "%~dp0"
if not exist models mkdir models
set "FILE=qwen2.5-0.5b-instruct-q4_0.gguf"
set "URL=https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/%FILE%"
if exist "models\%FILE%" (
  echo The model is already downloaded.
  exit /b 0
)
curl.exe -L --fail --retry 3 -C - -o "models\%FILE%.part" "%URL%"
if errorlevel 1 (
  echo Download with curl failed, trying PowerShell...
  if exist "models\%FILE%.part" del /q "models\%FILE%.part"
  powershell -NoProfile -ExecutionPolicy Bypass -Command "$ErrorActionPreference='Stop'; $ProgressPreference='SilentlyContinue'; try { Invoke-WebRequest -Uri '%URL%' -OutFile 'models\%FILE%.part' } catch { exit 1 }"
  if errorlevel 1 (
    echo The download failed.
    if exist "models\%FILE%.part" del /q "models\%FILE%.part"
    exit /b 1
  )
)
for %%A in ("models\%FILE%.part") do set "SIZE=%%~zA"
if not defined SIZE (
  echo The download failed.
  exit /b 1
)
if %SIZE% LSS 200000000 (
  echo The downloaded file is too small ^(%SIZE% bytes^) - it is not the model.
  del /q "models\%FILE%.part"
  exit /b 1
)
move /y "models\%FILE%.part" "models\%FILE%" >nul
echo Done.
exit /b 0
