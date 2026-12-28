; An installer of the kind most free programs use (NSIS, Modern UI 2): tests/msi/run.sh builds and runs it, 64-bit, and
; tests/wow64/run.sh the usual 32-bit one (X86 = x86-unicode or x86-ansi).
!ifdef X86
Target ${X86}
!define PF "$PROGRAMFILES"
!else
Target amd64-unicode
Unicode true
!define PF "$PROGRAMFILES64"
!endif
!include MUI2.nsh
!include LogicLib.nsh
!include Sections.nsh
Name "Nsis Test"
OutFile "${OUT}"
!ifdef USER
RequestExecutionLevel user
InstallDir "$LOCALAPPDATA\NsisUser"
!define ROOT HKCU
!define KEY "NsisUser"
!else
RequestExecutionLevel admin
InstallDir "${PF}\NsisTest"
!define ROOT HKLM
!define KEY "NsisTest"
!endif
InstallDirRegKey ${ROOT} "Software\${KEY}" "Dir"
SetCompressor /SOLID ${COMP}
ShowInstDetails show
!define MUI_ABORTWARNING
!define UN "Software\Microsoft\Windows\CurrentVersion\Uninstall\${KEY}"
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "license.txt"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN "$INSTDIR\ca.exe"
!define MUI_FINISHPAGE_RUN_PARAMETERS "$\"$INSTDIR\ran.txt$\" $\"from the finish page$\""
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"
Var T
Section "Program files" S1
  SectionIn RO
  SetOutPath "$INSTDIR"
  File "readme.txt"
  File "big.dat"
  File "ca.exe"
  SetOutPath "$INSTDIR\sub folder"
  File "extra.txt"
  WriteRegStr ${ROOT} "Software\${KEY}" "Dir" "$INSTDIR"
  WriteRegDWORD ${ROOT} "Software\${KEY}" "Num" 7
  WriteINIStr "$INSTDIR\test.ini" "main" "path" "$INSTDIR"
  ReadINIStr $T "$INSTDIR\test.ini" "main" "path"
  FileOpen $0 "$INSTDIR\log.txt" w
  FileWrite $0 "ini=$T$\r$\n"
  nsExec::ExecToStack '"$INSTDIR\ca.exe" "$INSTDIR\exec.txt" "ran" 3'
  Pop $1
  FileWrite $0 "exec=$1$\r$\n"
  System::Call 'kernel32::GetCurrentProcessId() i .r2'
  ${If} $2 > 0
    FileWrite $0 "system=ok$\r$\n"
  ${EndIf}
  System::Call 'kernel32::MulDiv(i 6, i 7, i 2) i .r3'
  FileWrite $0 "muldiv=$3$\r$\n"
!ifdef X86
  System::Call 'kernel32::GetCurrentProcess() p .r6'
  System::Call 'kernel32::IsWow64Process(p r6, *i .r7)'
  FileWrite $0 "wow=$7$\r$\n"
!endif
  UserInfo::GetAccountType
  Pop $4
  FileWrite $0 "account=$4$\r$\n"
  GetFullPathName $5 "$INSTDIR\sub folder\.."
  StrCmp $5 $INSTDIR 0 +2
  FileWrite $0 "full=ok$\r$\n"
  FileClose $0
  WriteUninstaller "$INSTDIR\uninstall.exe"
  WriteRegStr ${ROOT} "${UN}" "DisplayName" "Nsis Test"
  WriteRegStr ${ROOT} "${UN}" "DisplayVersion" "3.1"
  WriteRegStr ${ROOT} "${UN}" "Publisher" "Portals Tests"
  WriteRegStr ${ROOT} "${UN}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegDWORD ${ROOT} "${UN}" "EstimatedSize" 420
SectionEnd
Section "Start menu shortcut" S2
  SetOutPath "$INSTDIR"
  CreateDirectory "$SMPROGRAMS\Nsis Test"
  CreateShortcut "$SMPROGRAMS\Nsis Test\Read me.lnk" "$INSTDIR\readme.txt"
SectionEnd
Section /o "Not chosen" S3
  SetOutPath "$INSTDIR"
  File "rare.txt"
SectionEnd
!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${S1} "The program itself."
  !insertmacro MUI_DESCRIPTION_TEXT ${S2} "An entry in the Start menu."
  !insertmacro MUI_DESCRIPTION_TEXT ${S3} "Something few people need."
!insertmacro MUI_FUNCTION_DESCRIPTION_END
Section "Uninstall"
  Delete "$INSTDIR\*.*"
  Delete "$INSTDIR\sub folder\extra.txt"
  RMDir "$INSTDIR\sub folder"
  Delete "$SMPROGRAMS\Nsis Test\Read me.lnk"
  RMDir "$SMPROGRAMS\Nsis Test"
  RMDir "$INSTDIR"
  DeleteRegKey ${ROOT} "Software\${KEY}"
  DeleteRegKey ${ROOT} "${UN}"
SectionEnd
