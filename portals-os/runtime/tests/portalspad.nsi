; Test installer for the Portals Phase 2 install flow: a real NSIS installer
; that installs a 64-bit app, adds a Start menu shortcut and an uninstaller.
Unicode true
Target amd64-unicode
Name "PortalsPad"
OutFile "PortalsPad-Setup.exe"
InstallDir "$PROGRAMFILES64\PortalsPad"
RequestExecutionLevel admin
Page directory
Page instfiles

Section "Install"
  SetOutPath "$INSTDIR"
  File "PortalsPad.exe"
  WriteUninstaller "$INSTDIR\Uninstall.exe"
  CreateDirectory "$SMPROGRAMS\PortalsPad"
  CreateShortcut "$SMPROGRAMS\PortalsPad\PortalsPad.lnk" "$INSTDIR\PortalsPad.exe"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\PortalsPad" "DisplayName" "PortalsPad"
  WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\PortalsPad" "UninstallString" "$INSTDIR\Uninstall.exe"
SectionEnd

Section "Uninstall"
  Delete "$INSTDIR\PortalsPad.exe"
  Delete "$INSTDIR\Uninstall.exe"
  RMDir "$INSTDIR"
  Delete "$SMPROGRAMS\PortalsPad\PortalsPad.lnk"
  RMDir "$SMPROGRAMS\PortalsPad"
  DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\PortalsPad"
SectionEnd
