; Qwen Chat (Bantu) - per-user installer. Needs no administrator rights.
; Build:  makensis /DVERSION=1.0.0 installer.nsi   (run in the staging folder)

!ifndef VERSION
  !define VERSION "0.0.0"
!endif
!define APPNAME   "Qwen Chat (Bantu)"
!define MODEL_FILE "qwen2.5-0.5b-instruct-q4_0.gguf"
!define MODEL_URL  "https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF/resolve/main/${MODEL_FILE}"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\QwenChatBantu"

Unicode true
Name "${APPNAME}"
OutFile "Qwen-Chat-Setup.exe"
InstallDir "$LOCALAPPDATA\QwenChat"
RequestExecutionLevel user
SetCompressor /SOLID lzma
BrandingText "${APPNAME} ${VERSION}"

!include "MUI2.nsh"
!include "LogicLib.nsh"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\Qwen-Chat.bat"
!define MUI_FINISHPAGE_RUN_TEXT "Start Qwen Chat now"
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Section "Install"
  SetOutPath "$INSTDIR"
  File "bantu.exe"
  File "SplannesAI.exe"
  File "SplannesAI.ps1"
  File /r "gui"
  File "Qwen-Chat.bat"
  File "Qwen-Chat-LowMemory.bat"
  File "download-model.bat"
  File "README.txt"
  File /r "btext"
  File /r "btorch"
  File /r "numba"
  CreateDirectory "$INSTDIR\models"

  ; ---- download the model (skipped if it is already there) ----
  IfFileExists "$INSTDIR\models\${MODEL_FILE}" model_done
  DetailPrint "Downloading the Qwen2.5-0.5B model (about 400 MB). This can take several minutes..."
  nsExec::ExecToLog '"$SYSDIR\curl.exe" -L --fail --retry 3 -C - -sS -o "$INSTDIR\models\${MODEL_FILE}.part" "${MODEL_URL}"'
  Pop $0
  ${If} $0 != 0
    DetailPrint "curl returned $0; trying the fallback downloader..."
    Delete "$INSTDIR\models\${MODEL_FILE}.part"
    nsExec::ExecToLog `"$SYSDIR\cmd.exe" /c ""$INSTDIR\download-model.bat""`
    Pop $0
    IfFileExists "$INSTDIR\models\${MODEL_FILE}" 0 +2
      StrCpy $0 0
  ${EndIf}
  ${If} $0 == 0
    IfFileExists "$INSTDIR\models\${MODEL_FILE}.part" 0 +2
      Rename "$INSTDIR\models\${MODEL_FILE}.part" "$INSTDIR\models\${MODEL_FILE}"
    DetailPrint "Model downloaded."
  ${Else}
    DetailPrint "The model download failed (code $0)."
    MessageBox MB_OK|MB_ICONEXCLAMATION "The model could not be downloaded.$\r$\n$\r$\nThe program is installed. Connect to the internet and run 'download-model.bat' in:$\r$\n$INSTDIR" /SD IDOK
  ${EndIf}
  model_done:

  CreateDirectory "$SMPROGRAMS\Qwen Chat"
  CreateShortcut "$SMPROGRAMS\Qwen Chat\Qwen Chat.lnk" "$INSTDIR\Qwen-Chat.bat" "" "$INSTDIR\bantu.exe" 0
  CreateShortcut "$SMPROGRAMS\Qwen Chat\Qwen Chat (low memory).lnk" "$INSTDIR\Qwen-Chat-LowMemory.bat" "" "$INSTDIR\bantu.exe" 0
  CreateShortcut "$SMPROGRAMS\Qwen Chat\Uninstall Qwen Chat.lnk" "$INSTDIR\Uninstall.exe"
  CreateShortcut "$SMPROGRAMS\SplannesAI.lnk" "$INSTDIR\SplannesAI.exe" "" "$INSTDIR\SplannesAI.exe" 0
  CreateShortcut "$DESKTOP\SplannesAI.lnk" "$INSTDIR\SplannesAI.exe" "" "$INSTDIR\SplannesAI.exe" 0
  CreateShortcut "$DESKTOP\Qwen Chat.lnk" "$INSTDIR\Qwen-Chat.bat" "" "$INSTDIR\bantu.exe" 0

  WriteUninstaller "$INSTDIR\Uninstall.exe"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${APPNAME}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "Bantu"
  WriteRegStr HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" '"$INSTDIR\Uninstall.exe"'
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1
SectionEnd

Section "Uninstall"
  Delete "$DESKTOP\SplannesAI.lnk"
  Delete "$DESKTOP\Qwen Chat.lnk"
  RMDir /r "$SMPROGRAMS\Qwen Chat"
  DeleteRegKey HKCU "${UNINST_KEY}"
  RMDir /r "$INSTDIR"
SectionEnd
