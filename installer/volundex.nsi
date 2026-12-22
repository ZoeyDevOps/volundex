; ---------------------------------------------------------------------------
; Volundex - Windows installer (NSIS 3.10, Unicode)
; Version is passed in at build time: makensis /DAPP_VERSION=x.y.z volundex.nsi
;
; PER-MACHINE install, deliberately matching the MSI (installer\Product.wxs):
;   %ProgramFiles%\Volundex                              -> program files
;   HKLM\...\CurrentVersion\Uninstall\{ProductCode}    -> Settings > Apps
;   all-users Start Menu                               -> shortcuts
;   system PATH (HKLM\...\Session Manager\Environment) -> opt-in only
;
; The ARP key is the SAME GUID key the MSI registers under (the version-derived
; ProductCode, passed in as APP_ARP_ID - see build-installers.ps1), so ONE
; Intune detection rule keyed on ProductCode + DisplayVersion covers both
; packages. The two must never be installed on one machine (they would share
; one ARP key, and uninstalling one would drop the other's Settings entry and
; files), so each refuses to install over the other: .onInit below exits 1638
; when Windows Installer reports any Volundex MSI (by UpgradeCode), and the MSI's
; launch condition refuses while this setup's InstallDir value exists
; (review O55-04).
;
; Scriptable:
;   volundex-setup-<v>.exe /S             silent install to the default directory
;   volundex-setup-<v>.exe /S /D=C:\dir   silent install to a chosen directory
;   /ADD_PATH                           silent opt-in: add the system PATH entry
;   /DESKTOP                            silent opt-in: desktop shortcut
;   /LOG=<file>                         log location (default: %TEMP%\
;                                       volundex-setup-<version>.log)
; Exit codes: 0 success, 1602 user cancelled, 1603 installation failed,
;             1638 a Volundex MSI is already installed (remove it first),
;             3010 reserved (this installer never requires a reboot; it exists
;             so estate tooling can treat MSI and setup alike). See
;             docs\ENTERPRISE-INSTALL.md for the troubleshooting table.
;
; Build:  makensis /DAPP_VERSION=x.y.z installer\volundex.nsi
;         (installer\build-installers.ps1 does this and also passes
;          /DAPP_ARP_ID, /DAPP_SIZE_KB, /DAPP_URL and /DAPP_UPGRADE_CODE, plus
;          /DSIGN_CMD when it signs)
; Expects build\installer-payload to be staged with volundex.exe, LICENSE,
; NOTICE, README.md and volundex-path.exe.
;
; Why per-machine: the estate deploys through Intune/SCCM as the SYSTEM
; account. A per-user install would put the program and its registration in a
; profile nobody sees. GUI users get one UAC prompt, which is the honest price
; of machine-wide deployment.
; ---------------------------------------------------------------------------

Unicode true

!include "MUI2.nsh"
!include "FileFunc.nsh"
!include "LogicLib.nsh"
!include "nsDialogs.nsh"
!include "x64.nsh"

; --- Product metadata -------------------------------------------------------
; APP_VERSION comes from build-installers.ps1, which reads it from volundex.exe's
; VERSIONINFO - which CMake generated from src\volundex_version.h. That is the one
; version source; do not hard-code a number here (internal audit B4).
!define APP_NAME        "Volundex"
!ifndef APP_VERSION
  !error "APP_VERSION is undefined: pass /DAPP_VERSION=x.y.z (installer\build-installers.ps1 does this and reads it from volundex.exe)."
!endif
!define APP_VERSION4    "${APP_VERSION}.0"
!define APP_PUBLISHER   "The Volundex Authors"
; APP_URL comes from installer\publisher.json via build-installers.ps1, the one
; place the public URL is set (tools\publisher_url.py; review O55-01).
!ifndef APP_URL
  !error "APP_URL is undefined: pass /DAPP_URL=https://... (installer\build-installers.ps1 reads it from installer\publisher.json)."
!endif
; APP_UPGRADE_CODE is the MSI's UpgradeCode (the product lineage), used to ask
; Windows Installer whether any Volundex MSI is installed before this setup runs.
!ifndef APP_UPGRADE_CODE
  !error "APP_UPGRADE_CODE is undefined: pass /DAPP_UPGRADE_CODE={guid} (installer\build-installers.ps1 does this)."
!endif
!define APP_EXE         "volundex.exe"
!define APP_GUI         "VolundexApp.exe"
!define APP_COPYRIGHT   "Copyright 2026 The Volundex Authors"

; APP_ARP_ID is the ProductCode-shaped GUID the MSI registers under, derived by
; build-installers.ps1 exactly like the MSI's ProductCode
; (uuid5(dns, "dendro.permachine.x64:<version>")). Both packages writing the
; same HKLM ARP key is what makes one detection rule cover both.
!ifndef APP_ARP_ID
  !error "APP_ARP_ID is undefined: pass /DAPP_ARP_ID={guid} (installer\build-installers.ps1 derives it from APP_VERSION)."
!endif
!define ARP_ROOT "Software\Microsoft\Windows\CurrentVersion\Uninstall"
!define ARP_KEY "${ARP_ROOT}\${APP_ARP_ID}"
!define PRODUCT_KEY "Software\TheVolundexAuthors\Volundex"
; The first NSIS release predates the private ArpId value.
!define LEGACY_ARP_ID "{7F37B45B-BE11-58D8-BC78-A21C1AE2E6F3}"

; APP_SIZE_KB is the honest size of the staged payload in KB, computed by
; build-installers.ps1 from the actual files. The summary page must tell the
; truth about what lands on disk - no invented sizes.
!ifndef APP_SIZE_KB
  !error "APP_SIZE_KB is undefined: pass /DAPP_SIZE_KB=<kb> (installer\build-installers.ps1 computes it from the staged payload)."
!endif

; Snapshots are user data under the per-user profile, not machine data:
;   %LOCALAPPDATA%\Volundex\snapshots
; The uninstaller only deletes them when the user explicitly ticks the box.
!define SNAP_ROOT "$LOCALAPPDATA\Volundex"

; --- Paths ------------------------------------------------------------------
; Defaults match the repository layout; build-installers.ps1 stages the
; payload and creates dist\.
!ifndef PAYLOAD
  !define PAYLOAD "${__FILEDIR__}\..\build\installer-payload"
!endif
!ifndef DIST
  !define DIST "${__FILEDIR__}\..\dist"
!endif

Name "${APP_NAME} ${APP_VERSION}"
BrandingText "${APP_NAME} ${APP_VERSION}"
OutFile "${DIST}\volundex-setup-${APP_VERSION}.exe"

; Code signing (review O55-02). When build-installers.ps1 signs, it passes
; SIGN_CMD (a generated sign-file.cmd that runs signtool on its argument), and
; the uninstaller is signed here, right after makensis writes it and before it
; is embedded: the only point where uninstall.exe can be signed at all. The
; setup itself is signed by build-installers.ps1 after makensis finishes.
; `call` keeps cmd.exe from stripping the quotes around a path with spaces.
!ifdef SIGN_CMD
  !uninstfinalize 'call "${SIGN_CMD}" "%1"' = 0
!endif

InstallDir "$PROGRAMFILES64\Volundex"
InstallDirRegKey HKLM "Software\TheVolundexAuthors\Volundex" "InstallDir"
RequestExecutionLevel admin

SetCompressor /SOLID lzma
SetCompressorDictSize 32
CRCCheck on
XPStyle on

; --- Version resource -------------------------------------------------------
VIProductVersion "${APP_VERSION4}"
VIAddVersionKey "ProductName"     "${APP_NAME}"
VIAddVersionKey "CompanyName"     "${APP_PUBLISHER}"
VIAddVersionKey "FileDescription" "${APP_NAME} ${APP_VERSION} Setup"
VIAddVersionKey "FileVersion"     "${APP_VERSION4}"
VIAddVersionKey "ProductVersion"  "${APP_VERSION}"
VIAddVersionKey "LegalCopyright"  "${APP_COPYRIGHT}"

; --- Modern UI 2 ------------------------------------------------------------
!define MUI_ICON   "${__FILEDIR__}\volundex.ico"
!define MUI_UNICON "${__FILEDIR__}\volundex.ico"
!define MUI_ABORTWARNING

!define MUI_FINISHPAGE_RUN "$INSTDIR\${APP_GUI}"
; No --port: the server asks the OS for a free port and opens the browser at the
; port it actually bound, so a second user session on RDS/AVD/Citrix does not
; fail to bind 8787 and silently show nothing (internal audit M10).
!define MUI_FINISHPAGE_RUN_TEXT "Start Volundex now"
!define MUI_FINISHPAGE_NOREBOOTSUPPORT

; Wizard: welcome -> license -> install dir -> options (PATH / shortcuts) ->
; summary -> progress -> finish.
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${__FILEDIR__}\License.rtf"
!insertmacro MUI_PAGE_DIRECTORY
Page custom OptionsPageCreate OptionsPageLeave
Page custom SummaryPageCreate SummaryPageLeave
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_COMPONENTS
!insertmacro MUI_UNPAGE_INSTFILES

; MUI2 defines its own .onUserAbort (the abort-warning flow); hook ours in via
; the supported custom-function define instead of colliding with it.
!define MUI_CUSTOMFUNCTION_ABORT "OnUserAbortCustom"

!insertmacro MUI_LANGUAGE "English"

; --- Options shared by the custom pages -------------------------------------
Var bAddPath      ; 1 = add the system PATH entry (checkbox, default OFF)
Var bAddDesktop   ; 1 = desktop shortcut (checkbox, default OFF)
Var hCtlPathCheck
Var hCtlDesktopCheck

; --- Logging ----------------------------------------------------------------
; A readable trace of what the installer did, so a rollout that failed on one
; endpoint can be diagnosed without re-running it interactively.
Var previousArpId
Var gLogFile
Var gLogHandle

!macro _LogWrite _text
  ${If} $gLogFile != ""
    FileOpen $gLogHandle "$gLogFile" a
    ${If} $gLogHandle != ""
      FileWrite $gLogHandle "${_text}$\r$\n"
      FileClose $gLogHandle
    ${EndIf}
  ${EndIf}
!macroend
!define LogWrite "!insertmacro _LogWrite"

Function .onInit
  StrCpy $bAddPath 0
  StrCpy $bAddDesktop 0
  StrCpy $gLogFile "$TEMP\volundex-setup-${APP_VERSION}.log"

  ; The volundex.exe payload is 64-bit; refuse to install it on 32-bit Windows
  ; (msiexec would refuse the same way with error 1603).
  ${IfNot} ${RunningX64}
    SetErrorLevel 1603
    ${IfNot} ${Silent}
      MessageBox MB_ICONSTOP \
        "Volundex ${APP_VERSION} requires 64-bit Windows. This machine is 32-bit."
    ${EndIf}
    Quit
  ${EndIf}

  ; 64-bit registry view: the MSI (x64 package) registers in the 64-bit view,
  ; so both the re-install location read and every HKLM write below must use it.
  SetRegView 64

  ; Command-line options. /S and /D= are handled by NSIS itself; these are ours.
  ${GetOptions} $CMDLINE "/LOG=" $0
  ${IfNot} ${Errors}
    StrCpy $gLogFile $0
  ${EndIf}
  ${GetOptions} $CMDLINE "/ADD_PATH" $0
  ${IfNot} ${Errors}
    StrCpy $bAddPath 1
  ${EndIf}
  ${GetOptions} $CMDLINE "/DESKTOP" $0
  ${IfNot} ${Errors}
    StrCpy $bAddDesktop 1
  ${EndIf}

  ${LogWrite} "volundex setup ${APP_VERSION} starting (machine scope)"
  ${LogWrite} "default install dir: $PROGRAMFILES64\Volundex"

  ; Refuse to install on top of an MSI install of Volundex (review O55-04). Both
  ; packages register under one ARP key: stacked, uninstalling this setup would
  ; delete the MSI's Settings entry and files while Windows Installer (and an
  ; Intune ProductCode rule) still reports the product installed.
  ; MsiEnumRelatedProductsW finds any Volundex MSI by UpgradeCode, any version.
  System::Call 'msi::MsiEnumRelatedProductsW(w "${APP_UPGRADE_CODE}", i 0, i 0, w .r1) i .r0'
  ${If} $0 == 0
    ${LogWrite} "refused: the Volundex MSI $1 is installed; remove it before using this setup"
    SetErrorLevel 1638
    ${IfNot} ${Silent}
      MessageBox MB_ICONSTOP "Volundex is already installed from the MSI package (product $1).$\r$\n$\r$\nRepair, upgrade or remove it with the MSI or in Settings > Apps. This setup program cannot be installed on top of it."
    ${EndIf}
    Quit
  ${EndIf}

  ${If} ${Silent}
    Call _ApplyOptions
  ${EndIf}
FunctionEnd

; --- Custom pages -----------------------------------------------------------

Function OptionsPageCreate
  ${If} ${Silent}
    ; .onInit already mapped /ADD_PATH onto the section flags; never show
    ; wizard pages in silent mode.
    Call _ApplyOptions
    Abort
  ${EndIf}
  !insertmacro MUI_HEADER_TEXT "Optional setup" "Choose what else to set up. Everything here is optional."
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateCheckbox} 0 10u 100% 10u "Add the Volundex folder to the system PATH"
  Pop $hCtlPathCheck
  ${NSD_CreateLabel} 16u 24u 100% 20u "Lets every user run volundex in a terminal without typing the full path. New processes pick it up; already-open terminals need restarting. Off by default."
  Pop $0
  ${NSD_CreateCheckbox} 0 52u 100% 10u "Create a desktop shortcut (all users)"
  Pop $hCtlDesktopCheck
  ${NSD_CreateLabel} 16u 66u 100% 20u "Off by default. The Start Menu shortcut is always created."
  Pop $0
  ${NSD_SetState} $hCtlPathCheck $bAddPath
  ${NSD_SetState} $hCtlDesktopCheck $bAddDesktop
  nsDialogs::Show
FunctionEnd

Function OptionsPageLeave
  ${NSD_GetState} $hCtlPathCheck $bAddPath
  ${NSD_GetState} $hCtlDesktopCheck $bAddDesktop
  Call _ApplyOptions
FunctionEnd

Function SummaryPageCreate
  ${If} ${Silent}
    Abort
  ${EndIf}
  !insertmacro MUI_HEADER_TEXT "Ready to install" "Review the settings, then click Install."
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateLabel} 0 0 100% 10u "Version:  ${APP_VERSION}"
  Pop $0
  ${NSD_CreateLabel} 0 14u 100% 10u "Install to:  $INSTDIR"
  Pop $0
  ${If} $bAddPath = 1
    StrCpy $1 "yes"
  ${Else}
    StrCpy $1 "no"
  ${EndIf}
  ${NSD_CreateLabel} 0 32u 100% 10u "Add to system PATH:  $1"
  Pop $0
  ${If} $bAddDesktop = 1
    StrCpy $1 "yes"
  ${Else}
    StrCpy $1 "no"
  ${EndIf}
  ${NSD_CreateLabel} 0 46u 100% 10u "Desktop shortcut:  $1"
  Pop $0
  ${NSD_CreateLabel} 0 62u 100% 10u "Space required:  about ${APP_SIZE_KB} KB (plus the uninstaller)"
  Pop $0
  nsDialogs::Show
FunctionEnd

Function SummaryPageLeave
  ; nothing to do; InstFiles follows
FunctionEnd

; Volundex has no console window any more, so it is easy to forget that it is
; still open in some session. A running program cannot be overwritten or
; deleted, but it can be renamed: it keeps running from the renamed file until
; its window is closed, nobody loses a scan, and Windows removes the old file at
; the next restart. No restart is asked for or reported.
!macro FreeExe _file
  ${If} ${FileExists} "$INSTDIR\${_file}"
    ClearErrors
    FileOpen $9 "$INSTDIR\${_file}" a
    ${If} ${Errors}
      GetTempFileName $9 "$INSTDIR"
      Delete "$9"
      ClearErrors
      Rename "$INSTDIR\${_file}" "$9"
      ${If} ${Errors}
        ${LogWrite} "WARNING: ${_file} is in use and could not be moved aside"
      ${Else}
        Delete /REBOOTOK "$9"
        SetRebootFlag false
        ${LogWrite} "${_file} was in use; the running copy was moved to $9"
      ${EndIf}
    ${Else}
      FileClose $9
    ${EndIf}
    ClearErrors
  ${EndIf}
!macroend

; Only a direct child of the machine uninstall key can be retired. Never
; splice an unchecked registry value into a path. MSI and script installs
; do not have this private registration and matching NSIS uninstall command.
Function CheckPreviousSetup
  StrCpy $previousArpId ""
  ReadRegStr $0 HKLM "${PRODUCT_KEY}" "InstallDir"
  StrCmp $0 "" done
  StrCmp $0 "$INSTDIR" 0 conflict
  ReadRegStr $1 HKLM "${PRODUCT_KEY}" "ArpId"
  StrCmp $1 "" 0 known
  ReadRegStr $2 HKLM "${PRODUCT_KEY}" "Version"
  StrCmp $2 "1.0.0" 0 conflict
  StrCpy $1 "${LEGACY_ARP_ID}"
known:
  StrCmp $1 "${APP_ARP_ID}" done
  StrCpy $2 0
next:
  EnumRegKey $3 HKLM "${ARP_ROOT}" $2
  StrCmp $3 "" conflict
  IntOp $2 $2 + 1
  StrCmp $3 $1 0 next
  ReadRegDWORD $4 HKLM "${ARP_ROOT}\$3" "WindowsInstaller"
  StrCmp $4 1 conflict
  ReadRegStr $4 HKLM "${ARP_ROOT}\$3" "DisplayName"
  StrCmp $4 "${APP_NAME}" 0 conflict
  ReadRegStr $4 HKLM "${ARP_ROOT}\$3" "Publisher"
  StrCmp $4 "${APP_PUBLISHER}" 0 conflict
  ReadRegStr $4 HKLM "${ARP_ROOT}\$3" "InstallLocation"
  StrCmp $4 "$INSTDIR" 0 conflict
  ReadRegStr $4 HKLM "${ARP_ROOT}\$3" "UninstallString"
  StrCmp $4 '"$INSTDIR\uninstall.exe"' 0 conflict
  StrCpy $previousArpId $3
  Goto done
conflict:
  ${LogWrite} "Previous setup registration or install directory differs. Remove the old setup before installing."
  MessageBox MB_ICONSTOP "Remove the previous Volundex setup before installing to a different directory or replacing a conflicting registration." /SD IDOK
  SetErrorLevel 1638
  Quit
done:
  ClearErrors
FunctionEnd

; --- Installer sections -----------------------------------------------------

Section "Volundex (required)" SEC_MAIN
  SectionIn RO

  Call CheckPreviousSetup
  SetOutPath "$INSTDIR"
  SetOverwrite on
  !insertmacro FreeExe "${APP_EXE}"
  !insertmacro FreeExe "${APP_GUI}"
  File "${PAYLOAD}\${APP_EXE}"
  File "${PAYLOAD}\${APP_GUI}"
  File "${PAYLOAD}\LICENSE"
  File "${PAYLOAD}\NOTICE"
  File "${PAYLOAD}\README.md"
  ${LogWrite} "payload copied to $INSTDIR"

  WriteUninstaller "$INSTDIR\uninstall.exe"

  ; All-users Start Menu: GUI entry and a CLI prompt opened in the install dir.
  SetShellVarContext all
  CreateDirectory "$SMPROGRAMS\Volundex"
  CreateShortcut "$SMPROGRAMS\Volundex\Volundex.lnk" "$INSTDIR\${APP_GUI}" \
                 "" "$INSTDIR\${APP_GUI}" 0 SW_SHOWNORMAL "" \
                 "See what fills your disk"
  CreateShortcut "$SMPROGRAMS\Volundex\Volundex CLI.lnk" "$SYSDIR\cmd.exe" \
                 '/k cd /d "$INSTDIR"' "$INSTDIR\${APP_EXE}" 0 SW_SHOWNORMAL "" \
                 "Command prompt in the Volundex install folder"
  ${LogWrite} "start menu shortcuts created (all users)"

  ${If} $bAddDesktop = 1
    CreateShortcut "$DESKTOP\Volundex.lnk" "$INSTDIR\${APP_GUI}" \
                   "" "$INSTDIR\${APP_GUI}" 0 SW_SHOWNORMAL "" \
                   "See what fills your disk"
    ${LogWrite} "desktop shortcut created (all users)"
  ${EndIf}

  ; Settings > Apps entry (per-machine, 64-bit view), the same GUID key the
  ; MSI registers under - see the APP_ARP_ID note at the top of this file.
  ; NoModify/NoRepair are truthful here: the NSIS uninstaller cannot repair.
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  ClearErrors
  WriteRegStr   HKLM "${ARP_KEY}" "DisplayName"     "${APP_NAME}"
  WriteRegStr   HKLM "${ARP_KEY}" "DisplayVersion"  "${APP_VERSION}"
  WriteRegStr   HKLM "${ARP_KEY}" "Publisher"       "${APP_PUBLISHER}"
  WriteRegStr   HKLM "${ARP_KEY}" "DisplayIcon"     "$INSTDIR\${APP_EXE}"
  WriteRegStr   HKLM "${ARP_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr   HKLM "${ARP_KEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr   HKLM "${ARP_KEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegStr   HKLM "${ARP_KEY}" "URLInfoAbout"    "${APP_URL}"
  WriteRegStr   HKLM "${ARP_KEY}" "HelpLink"        "${APP_URL}"
  WriteRegDWORD HKLM "${ARP_KEY}" "NoModify"        1
  WriteRegDWORD HKLM "${ARP_KEY}" "NoRepair"        1
  WriteRegDWORD HKLM "${ARP_KEY}" "EstimatedSize"   $0

  ; Private product key: records what a re-install needs to know. It is not
  ; the uninstall entry; the uninstaller removes it with everything else.
  ; Publish the replacement first. Failed registrations leave the previous
  ; entry in place, and the installer reports the failure to its caller.
  IfErrors registrationFailed
  StrCmp $previousArpId "" registered
  DeleteRegKey /ifnosubkeys HKLM "${ARP_ROOT}\$previousArpId"
  IfErrors registrationFailed
  ${LogWrite} "Retired previous setup registration $previousArpId"
registered:
  ClearErrors
  WriteRegStr HKLM "${PRODUCT_KEY}" "InstallDir" "$INSTDIR"
  WriteRegStr HKLM "${PRODUCT_KEY}" "Version"    "${APP_VERSION}"
  WriteRegStr HKLM "${PRODUCT_KEY}" "ArpId"      "${APP_ARP_ID}"
  IfErrors registrationFailed registrationOk
registrationFailed:
  ${LogWrite} "Could not update the Volundex uninstall registration"
  SetErrorLevel 1603
  Quit
registrationOk:
  ${LogWrite} "HKLM registration written (ARP key ${APP_ARP_ID})"
SectionEnd

Section /o "Add Volundex to the system PATH" SEC_PATH
  ; PATH is edited by a small helper rather than by NSIS string variables:
  ; NSIS caps strings at 1024 characters and a system PATH can be longer than
  ; that (truncating it would drop unrelated entries). The helper rewrites
  ; only the single entry, keeps REG_EXPAND_SZ intact and broadcasts
  ; WM_SETTINGCHANGE. --machine targets HKLM Session Manager Environment,
  ; because a silent estate install runs as SYSTEM and a per-user PATH entry
  ; would land in a profile no user ever runs from.
  InitPluginsDir
  File "/oname=$PLUGINSDIR\volundex-path.exe" "${PAYLOAD}\volundex-path.exe"
  nsExec::ExecToStack '"$PLUGINSDIR\volundex-path.exe" add "$INSTDIR" --machine'
  Pop $0
  Pop $1
  ${If} $0 != 0
    ${LogWrite} "WARNING: system PATH update failed (volundex-path.exe exit $0)"
    IfSilent +2 0
    MessageBox MB_ICONEXCLAMATION|MB_OK \
      "Volundex was installed, but its folder could not be added to the system PATH.$\r$\n$\r$\nYou can add $INSTDIR manually, or run volundex.exe from that folder."
  ${Else}
    ${LogWrite} "system PATH entry added: $INSTDIR"
  ${EndIf}
SectionEnd

; Map the wizard/option choices onto the section flags so a silent run behaves
; exactly like the ticks the wizard would have produced. Defined after the
; sections because ${SEC_PATH} (the section index define) only exists once the
; Section declaration has been compiled.
; Called from .onInit and again from OptionsPageLeave (which runs after Back
; from the Summary page too), so re-apply the flags on every call instead of
; latching once — a PATH tick changed after Back must reach the section flag.
Function _ApplyOptions
  ${If} $bAddPath = 1
    SectionSetFlags ${SEC_PATH} ${SF_SELECTED}
  ${Else}
    SectionSetFlags ${SEC_PATH} 0
  ${EndIf}
FunctionEnd

; --- Uninstaller ------------------------------------------------------------

Function un.onInit
  StrCpy $gLogFile "$TEMP\volundex-uninstall-${APP_VERSION}.log"
  ${IfNot} ${RunningX64}
    Quit
  ${EndIf}
  SetRegView 64
  ${LogWrite} "volundex uninstaller ${APP_VERSION} starting"
FunctionEnd

Section "Uninstall"
  SectionIn RO

  ; Take the directory out of the system PATH first, while the helper works.
  InitPluginsDir
  File "/oname=$PLUGINSDIR\volundex-path.exe" "${PAYLOAD}\volundex-path.exe"
  nsExec::ExecToStack '"$PLUGINSDIR\volundex-path.exe" remove "$INSTDIR" --machine'
  Pop $0
  Pop $1
  ${If} $0 == 0
    ${LogWrite} "system PATH entry removed"
  ${Else}
    ${LogWrite} "WARNING: system PATH removal failed (volundex-path.exe exit $0)"
  ${EndIf}

  SetShellVarContext all
  Delete "$SMPROGRAMS\Volundex\Volundex.lnk"
  Delete "$SMPROGRAMS\Volundex\Volundex CLI.lnk"
  RMDir  "$SMPROGRAMS\Volundex"
  Delete "$DESKTOP\Volundex.lnk"
  ${LogWrite} "shortcuts removed"

  !insertmacro FreeExe "${APP_EXE}"
  !insertmacro FreeExe "${APP_GUI}"
  Delete "$INSTDIR\${APP_EXE}"
  Delete "$INSTDIR\${APP_GUI}"
  Delete "$INSTDIR\LICENSE"
  Delete "$INSTDIR\NOTICE"
  Delete "$INSTDIR\README.md"
  Delete "$INSTDIR\uninstall.exe"
  RMDir  "$INSTDIR"
  ${If} ${FileExists} "$INSTDIR\*.*"
    RMDir /REBOOTOK "$INSTDIR"     ; a copy moved aside above is still running
    SetRebootFlag false
  ${EndIf}
  ${LogWrite} "files removed"

  DeleteRegKey HKLM "${ARP_KEY}"
  DeleteRegKey HKLM "Software\TheVolundexAuthors\Volundex"
  ${LogWrite} "uninstall finished"
SectionEnd

; Opt-in only: snapshots live in %LOCALAPPDATA%\Volundex\snapshots, outside the
; install directory, and are user data. They survive an uninstall unless this
; box is ticked.
Section /o "un.Delete my saved snapshots" SEC_UN_SNAP
  ; The Uninstall section switched to the all-users context for the Start Menu;
  ; in that context $LOCALAPPDATA is the all-users folder (ProgramData), not the
  ; profile the snapshots live in. Switch back first (review O55-09). With an
  ; over-the-shoulder UAC prompt the uninstaller runs as the approving admin,
  ; so this is that account's profile - the description below says so.
  SetShellVarContext current
  ${LogWrite} "deleting snapshots under ${SNAP_ROOT}\snapshots"
  RMDir /r "${SNAP_ROOT}\snapshots"
  RMDir "${SNAP_ROOT}"
SectionEnd

!insertmacro MUI_UNFUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SEC_UN_SNAP} \
    "Also delete ${SNAP_ROOT}\snapshots (the profile of the account running this uninstaller). Leave this unticked to keep your scans for a future reinstall."
!insertmacro MUI_UNFUNCTION_DESCRIPTION_END

; --- Exit codes -------------------------------------------------------------
; NSIS exits 0 when the installer completes. Failure paths set explicit codes:
Function .onInstFailed
  ${LogWrite} "FAILED: installation did not complete (exit 1603)"
  SetErrorLevel 1603
FunctionEnd

Function OnUserAbortCustom
  ${LogWrite} "cancelled by the user (exit 1602)"
  SetErrorLevel 1602
  Quit
FunctionEnd

Function .onInstSuccess
  ${LogWrite} "install finished successfully at $INSTDIR (exit 0)"
FunctionEnd
