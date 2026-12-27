; anyshot's Windows installer (NSIS 3): per user, "Open with" entries, and upgrades.
;
; The Electron version (0.5.0 and older) runs this file from its own updater with
; `--updated /S --force-run`, and so does the current one. Without --force-run a silent
; install doesn't start the app.

!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"
!include "x64.nsh"

!ifndef APP_VERSION
  !define APP_VERSION "1.0.0"
!endif

!define APP_NAME "anyshot"
!define APP_PUBLISHER "anyshot contributors"
!define APP_EXE "anyshot.exe"
!define APP_PROGID "anyshot.Image"
!define APP_KEY "Software\Classes\Applications\${APP_EXE}"
!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${APP_NAME}"
!define RUN_KEY "Software\Microsoft\Windows\CurrentVersion\Run"
; Where the Electron version registered itself and its "Launch at login".
!define OLD_ID "8e6f8821-e7d7-5078-873d-67990c6659b1"
!define OLD_UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\${OLD_ID}"
!define OLD_RUN_VALUE "electron.app.anyshot"
!define APPROVED_KEY "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"

Name "${APP_NAME} ${APP_VERSION}"
OutFile "..\..\dist\anyshot-Setup-${APP_VERSION}-x64.exe"
InstallDir "$LOCALAPPDATA\Programs\${APP_NAME}"
RequestExecutionLevel user
SetCompressor /SOLID lzma
Unicode true

; Branding & icons
!define MUI_ICON "anyshot.ico"
!define MUI_UNICON "anyshot.ico"
!define MUI_ABORTWARNING
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_EXE}"
!define MUI_FINISHPAGE_RUN_TEXT "Launch ${APP_NAME}"
!define MUI_FINISHPAGE_TEXT "${APP_NAME} has been installed on your computer.$\r$\n$\r$\nIt runs in your Windows system tray. Its Settings show and change the shortcuts."

; Installer pages
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

; Uninstaller pages
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_UNPAGE_FINISH

!insertmacro MUI_LANGUAGE "English"

!macro anyshotOpenWith EXT
  WriteRegStr HKCU "Software\Classes\.${EXT}\OpenWithProgids" "${APP_PROGID}" ""
  WriteRegStr HKCU "${APP_KEY}\SupportedTypes" ".${EXT}" ""
!macroend

!macro anyshotRemoveOpenWith EXT
  DeleteRegValue HKCU "Software\Classes\.${EXT}\OpenWithProgids" "${APP_PROGID}"
!macroend

Var OldDir     ; folder of an Electron version that has to go, or empty
Var OldScope   ; "currentuser" or "allusers"
Var ForceRun

Function .onInit
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "--force-run" $1
  ${IfNot} ${Errors}
    StrCpy $ForceRun 1
  ${EndIf}

  StrCpy $OldScope "currentuser"
  ReadRegStr $OldDir HKCU "Software\${OLD_ID}" "InstallLocation"
  ${If} $OldDir == ""
    ${If} ${RunningX64}
      SetRegView 64
    ${EndIf}
    ReadRegStr $OldDir HKLM "Software\${OLD_ID}" "InstallLocation"
    SetRegView lastused
    StrCpy $OldScope "allusers"
  ${EndIf}
  ${IfNot} ${FileExists} "$OldDir\Uninstall ${APP_NAME}.exe"
    StrCpy $OldDir ""
  ${EndIf}

  ; Stay in the folder the user chose before, unless /D= names another one.
  ${If} $INSTDIR == "$LOCALAPPDATA\Programs\${APP_NAME}"
    ReadRegStr $0 HKCU "${UNINST_KEY}" "InstallLocation"
    ${If} $0 != ""
      StrCpy $INSTDIR $0
    ${ElseIf} $OldDir != ""
    ${AndIf} $OldScope == "currentuser"
      StrCpy $INSTDIR $OldDir
    ${EndIf}
  ${EndIf}
FunctionEnd

; Waits for the app to end by itself, then ends it. Never with taskkill /T: this installer may
; be a child of the running app.
!macro closeApp UN
Function ${UN}closeApp
  StrCpy $1 0
  ${Do}
    nsExec::ExecToStack 'cmd /c tasklist /FI "IMAGENAME eq ${APP_EXE}" /NH | find /I "${APP_EXE}"'
    Pop $0
    Pop $2
    ${If} $0 != 0
      ${ExitDo}
    ${EndIf}
    ${If} $1 >= 6
      nsExec::ExecToStack 'taskkill /IM ${APP_EXE} /F'
      Pop $0
      Pop $2
    ${EndIf}
    IntOp $1 $1 + 1
    Sleep 500
  ${LoopUntil} $1 > 20
FunctionEnd
!macroend
!insertmacro closeApp ""
!insertmacro closeApp "un."

; Runs the Electron version's own uninstaller the way its installer did for an update: settings
; and history stay.
Function removeOldVersion
  ${If} $OldDir == ""
    Return
  ${EndIf}
  DetailPrint "Removing the previous version..."
  InitPluginsDir
  CopyFiles /SILENT "$OldDir\Uninstall ${APP_NAME}.exe" "$PLUGINSDIR\old-uninstaller.exe"
  StrCpy $1 "/S /KEEP_APP_DATA /$OldScope --updated _?=$OldDir"
  ClearErrors
  ${If} $OldScope == "allusers"
    ExecShellWait "runas" "$PLUGINSDIR\old-uninstaller.exe" "$1"
  ${Else}
    ExecWait '"$PLUGINSDIR\old-uninstaller.exe" $1' $0
  ${EndIf}
  ${If} ${FileExists} "$OldDir\resources\app.asar"
    ; Not removed, for example because Windows' question was declined. Leave it as it was.
    ${If} $ForceRun == 1
      Exec '"$OldDir\${APP_EXE}"'
    ${EndIf}
    MessageBox MB_OK|MB_ICONSTOP "The previous version of ${APP_NAME} could not be removed. Uninstall it in Windows' Settings, then run this installer again. Your settings and history are kept." /SD IDOK
    SetErrorLevel 2
    Quit
  ${EndIf}
  Delete "$OldDir\Uninstall ${APP_NAME}.exe"
  RMDir "$OldDir"
  Delete "$SMPROGRAMS\${APP_NAME}.lnk"
  DeleteRegKey HKCU "Software\${OLD_ID}"
  DeleteRegKey HKCU "${OLD_UNINST_KEY}"
  ; Its updater kept a copy of the last installer here (about 140 MB).
  Delete "$LOCALAPPDATA\anyshot-updater\installer.exe"
FunctionEnd

Function moveAutostart
  ReadRegStr $0 HKCU "${RUN_KEY}" "${OLD_RUN_VALUE}"
  ${If} $0 != ""
    ; An entry switched off in Task Manager (its first byte is 03) stays off.
    nsExec::ExecToStack 'cmd /c reg query "HKCU\${APPROVED_KEY}" /v "${OLD_RUN_VALUE}" | find "REG_BINARY    03"'
    Pop $1
    Pop $2
    WriteRegStr HKCU "${RUN_KEY}" "${APP_NAME}" '"$INSTDIR\${APP_EXE}" --tray'
    ${If} $1 == 0
      WriteRegBin HKCU "${APPROVED_KEY}" "${APP_NAME}" 030000000000000000000000
    ${EndIf}
    DeleteRegValue HKCU "${RUN_KEY}" "${OLD_RUN_VALUE}"
    DeleteRegValue HKCU "${APPROVED_KEY}" "${OLD_RUN_VALUE}"
  ${EndIf}
FunctionEnd

Section "${APP_NAME} (required)" SecCore
  SectionIn RO

  Call closeApp
  Call removeOldVersion
  Call moveAutostart

  SetOutPath "$INSTDIR"
  File "..\..\dist\${APP_EXE}"
  File "anyshot.ico"
  File "..\..\LICENSE"
  File "..\..\README.md"
  File "/oname=noto-emoji-LICENSE.txt" "..\..\crates\engine\native\stamps\LICENSE.txt"

  ; The same place as before, so a pinned entry keeps working.
  CreateShortcut "$SMPROGRAMS\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\anyshot.ico" 0

  ; Write Uninstaller
  WriteUninstaller "$INSTDIR\Uninstall ${APP_NAME}.exe"

  ; Register in Windows Apps & Features / Add or Remove Programs
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayName" "${APP_NAME}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayVersion" "${APP_VERSION}"
  WriteRegStr HKCU "${UNINST_KEY}" "Publisher" "${APP_PUBLISHER}"
  WriteRegStr HKCU "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\${APP_EXE},0"
  WriteRegStr HKCU "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINST_KEY}" "UninstallString" '"$INSTDIR\Uninstall ${APP_NAME}.exe"'
  WriteRegStr HKCU "${UNINST_KEY}" "QuietUninstallString" '"$INSTDIR\Uninstall ${APP_NAME}.exe" /S'
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINST_KEY}" "NoRepair" 1

  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKCU "${UNINST_KEY}" "EstimatedSize" "$0"

  ; Register Explorer "Open with" for images and .anyshot projects (matching original installer.nsh)
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}" "" "Image"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}\DefaultIcon" "" "$INSTDIR\${APP_EXE},0"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}\shell\open" "FriendlyAppName" "${APP_NAME}"
  WriteRegStr HKCU "Software\Classes\${APP_PROGID}\shell\open\command" "" '"$INSTDIR\${APP_EXE}" "%1"'
  WriteRegStr HKCU "${APP_KEY}" "FriendlyAppName" "${APP_NAME}"
  WriteRegStr HKCU "${APP_KEY}\DefaultIcon" "" "$INSTDIR\${APP_EXE},0"
  WriteRegStr HKCU "${APP_KEY}\shell\open\command" "" '"$INSTDIR\${APP_EXE}" "%1"'
  !insertmacro anyshotOpenWith "png"
  !insertmacro anyshotOpenWith "jpg"
  !insertmacro anyshotOpenWith "jpeg"
  !insertmacro anyshotOpenWith "webp"
  !insertmacro anyshotOpenWith "gif"
  !insertmacro anyshotOpenWith "bmp"
  !insertmacro anyshotOpenWith "anyshot"
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd

Section /o "Create Desktop shortcut" SecDesktop
  CreateShortcut "$DESKTOP\${APP_NAME}.lnk" "$INSTDIR\${APP_EXE}" "" "$INSTDIR\anyshot.ico" 0
SectionEnd

LangString DESC_SecCore ${LANG_ENGLISH} "Install ${APP_NAME}, Start Menu shortcuts, and Explorer Open With integration."
LangString DESC_SecDesktop ${LANG_ENGLISH} "Place a shortcut for ${APP_NAME} on your Desktop."

!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecCore} $(DESC_SecCore)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesktop} $(DESC_SecDesktop)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

Function .onInstSuccess
  ${If} ${Silent}
  ${AndIf} $ForceRun == 1
    Exec '"$INSTDIR\${APP_EXE}" --tray'
  ${EndIf}
FunctionEnd

Section "Uninstall"
  Call un.closeApp

  Delete "$INSTDIR\${APP_EXE}"
  Delete "$INSTDIR\anyshot.ico"
  Delete "$INSTDIR\LICENSE"
  Delete "$INSTDIR\noto-emoji-LICENSE.txt"
  Delete "$INSTDIR\README.md"
  Delete "$INSTDIR\Uninstall ${APP_NAME}.exe"
  RMDir "$INSTDIR"

  Delete "$SMPROGRAMS\${APP_NAME}.lnk"
  Delete "$DESKTOP\${APP_NAME}.lnk"

  DeleteRegValue HKCU "${RUN_KEY}" "${APP_NAME}"
  DeleteRegValue HKCU "${APPROVED_KEY}" "${APP_NAME}"
  DeleteRegKey HKCU "${UNINST_KEY}"

  !insertmacro anyshotRemoveOpenWith "png"
  !insertmacro anyshotRemoveOpenWith "jpg"
  !insertmacro anyshotRemoveOpenWith "jpeg"
  !insertmacro anyshotRemoveOpenWith "webp"
  !insertmacro anyshotRemoveOpenWith "gif"
  !insertmacro anyshotRemoveOpenWith "bmp"
  !insertmacro anyshotRemoveOpenWith "anyshot"
  DeleteRegKey HKCU "Software\Classes\${APP_PROGID}"
  DeleteRegKey HKCU "${APP_KEY}"
  System::Call 'shell32::SHChangeNotify(i 0x08000000, i 0, p 0, p 0)'
SectionEnd
