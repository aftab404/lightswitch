; Installs Lightswitch for the current user, without administrator rights. build.sh passes VERSION, and OUT for the folder
; with Lightswitch.exe and app.ico in it. LightswitchSetup.exe /S installs without asking anything.
Unicode true
Target amd64-unicode ; like the app
SetCompressor /SOLID lzma
ManifestDPIAware true
ManifestSupportedOS Win10
RequestExecutionLevel user

!include LogicLib.nsh
!include MUI2.nsh
!include WinVer.nsh

!define UNINSTALL_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Lightswitch"
!define RUN_KEY "Software\Microsoft\Windows\CurrentVersion\Run"
!define APPROVED_KEY "Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run"

Name "Lightswitch"
OutFile "${OUT}/LightswitchSetup.exe"
InstallDir "$LOCALAPPDATA\Programs\Lightswitch"
BrandingText "Lightswitch ${VERSION}"

VIProductVersion "${VERSION_FOUR}"
VIAddVersionKey ProductName "Lightswitch"
VIAddVersionKey ProductVersion "${VERSION}"
VIAddVersionKey FileVersion "${VERSION}"
VIAddVersionKey FileDescription "Lightswitch Setup"
VIAddVersionKey CompanyName "Aftab Khan"
VIAddVersionKey LegalCopyright "(c) 2026 Aftab Khan. MIT License."

!define MUI_ICON "${OUT}/app.ico"
!define MUI_UNICON "${OUT}/app.ico"
!define MUI_WELCOMEFINISHPAGE_BITMAP "${OUT}/installer.bmp"
!define MUI_UNWELCOMEFINISHPAGE_BITMAP "${OUT}/installer.bmp"
!define MUI_WELCOMEPAGE_TITLE "Lightswitch ${VERSION}"
!define MUI_WELCOMEPAGE_TEXT "Jump to any window, browser tab or app by typing a few letters of it.$\r$\n$\r$\nLightswitch installs for you only, needs no administrator rights and replaces an earlier version, keeping your settings and pins. It's free and open source under the MIT License.$\r$\n$\r$\nClick Install to start."
!define MUI_FINISHPAGE_TITLE "Lightswitch is installed"
!define MUI_FINISHPAGE_TEXT "It runs in the background, with its icon at the right end of the taskbar. Press Alt+Space to open it."
!define MUI_FINISHPAGE_RUN "$INSTDIR\Lightswitch.exe"
!define MUI_FINISHPAGE_RUN_TEXT "Start Lightswitch"
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; Asks a running Lightswitch to quit and waits for that. If it doesn't, it's ended: its settings are saved as they change.
!macro QuitLightswitch
    ${If} ${FileExists} "$INSTDIR\Lightswitch.exe"
        ExecWait '"$INSTDIR\Lightswitch.exe" --quit'
    ${EndIf}
    nsExec::Exec 'taskkill /F /IM Lightswitch.exe'
    Pop $0
    Sleep 200
!macroend

Function .onInit
    ${IfNot} ${AtLeastWin10}
        MessageBox MB_OK|MB_ICONSTOP "Lightswitch needs Windows 10 or later." /SD IDOK
        Abort
    ${EndIf}
FunctionEnd

Section
    !insertmacro QuitLightswitch
    SetOutPath "$INSTDIR"
    File "${OUT}/Lightswitch.exe"
    WriteUninstaller "$INSTDIR\Uninstall.exe"
    CreateShortcut "$SMPROGRAMS\Lightswitch.lnk" "$INSTDIR\Lightswitch.exe"

    WriteRegStr HKCU "${UNINSTALL_KEY}" DisplayName "Lightswitch"
    WriteRegStr HKCU "${UNINSTALL_KEY}" DisplayVersion "${VERSION}"
    WriteRegStr HKCU "${UNINSTALL_KEY}" DisplayIcon "$INSTDIR\Lightswitch.exe"
    WriteRegStr HKCU "${UNINSTALL_KEY}" Publisher "Aftab Khan"
    WriteRegStr HKCU "${UNINSTALL_KEY}" URLInfoAbout "https://aftab404.github.io/lightswitch/"
    WriteRegStr HKCU "${UNINSTALL_KEY}" InstallLocation "$INSTDIR"
    WriteRegStr HKCU "${UNINSTALL_KEY}" UninstallString '"$INSTDIR\Uninstall.exe"'
    WriteRegStr HKCU "${UNINSTALL_KEY}" QuietUninstallString '"$INSTDIR\Uninstall.exe" /S'
    WriteRegDWORD HKCU "${UNINSTALL_KEY}" NoModify 1
    WriteRegDWORD HKCU "${UNINSTALL_KEY}" NoRepair 1
    SectionGetSize 0 $0
    WriteRegDWORD HKCU "${UNINSTALL_KEY}" EstimatedSize $0
SectionEnd

; Leaves nothing behind, pins and settings included.
Section Uninstall
    !insertmacro QuitLightswitch
    Delete "$SMPROGRAMS\Lightswitch.lnk"
    Delete "$INSTDIR\Lightswitch.exe"
    Delete "$INSTDIR\Uninstall.exe"
    RMDir "$INSTDIR"
    DeleteRegValue HKCU "${RUN_KEY}" "Lightswitch"
    DeleteRegValue HKCU "${APPROVED_KEY}" "Lightswitch"
    DeleteRegKey HKCU "Software\Lightswitch"
    DeleteRegKey HKCU "${UNINSTALL_KEY}"
SectionEnd
