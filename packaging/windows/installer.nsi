Unicode true
Name "Cafe"
OutFile "${OUTPUT}"
InstallDir "$LOCALAPPDATA\Programs\Cafe"
RequestExecutionLevel user
!define UNINSTALL "Software\Microsoft\Windows\CurrentVersion\Uninstall\rpxrecomp"
Page directory
Page instfiles
UninstPage uninstConfirm
UninstPage instfiles

Section
    SetOutPath "$INSTDIR"
    File /r "${STAGE}/*"
    WriteUninstaller "$INSTDIR\uninstall.exe"
    CreateShortcut "$SMPROGRAMS\Cafe.lnk" "$INSTDIR\bin\cafe.exe"
    WriteRegStr HKCU "${UNINSTALL}" "DisplayName" "Cafe (rpxrecomp)"
    WriteRegStr HKCU "${UNINSTALL}" "DisplayIcon" "$INSTDIR\bin\cafe.exe"
    WriteRegStr HKCU "${UNINSTALL}" "UninstallString" '"$INSTDIR\uninstall.exe"'
SectionEnd

Section "Uninstall"
    Delete "$SMPROGRAMS\Cafe.lnk"
    DeleteRegKey HKCU "${UNINSTALL}"
    !include "${MANIFEST}"
    Delete "$INSTDIR\uninstall.exe"
    RMDir "$INSTDIR"
SectionEnd
