; Farpoint host for Windows: installer and uninstaller (NSIS 3, Unicode). Built in the Windows build
; guest by `python3 tools/winguest/winguest.py installer`, which stages the files and passes:
;   /DVERSION=0.2.N   /DSRC=<staging dir>   /DOUT=<setup exe>
; Staging layout: dist\ (farpoint-host.exe, its DLLs, farpoint_cam.dll), idd\ (farpoint_idd.inf/.dll/.cat),
; farpoint-test.cer (the certificate the drivers are signed with), USBip-*-x64.exe (usbip-win2, BSD-2).
;
; What it does (the Windows counterpart of deploy/host/install.sh + farpoint-host-setup):
;   files        to Program Files\Farpoint (the host stopped while they are replaced; no dialogs until it
;                runs again, so a setup run from a Farstation session cannot strand its user)
;   certificate  "Farpoint Test Signing" trusted (Root + TrustedPublisher): the display driver is signed
;                with it until it is attestation-signed (it loads with Secure Boot on: verified 2026-11-28)
;   driver       farpoint-idd, the virtual monitors (farpoint-host --install-driver)
;   usbip-win2   remote USB, installed silently when missing (a restart finishes it)
;   audio        Virtual Audio Cable (installed by the user: it has no silent install and a paid licence):
;                a page explains and checks for it; set to two cables (farpoint-host --setup-vac). The host
;                names and selects the devices itself on its next start (host/win/audio_win.h).
;   power        no sleep on AC power (the PC stays reachable); Wake-on-LAN armed on wired adapters
;   network      offers to make a Public network Private (the firewall rules are for private networks)
;   service      FarpointHost, starts at boot; firewall: TCP+UDP 47100 and the host's own UDP
;   pairing      the pairing code on the last page
; The uninstaller removes all of that except Virtual Audio Cable and usbip-win2 (separate programs, in
; Settings > Apps) and, if wanted, keeps the pairing and settings in ProgramData\Farpoint.

Unicode true
SetCompressor /SOLID lzma

!include MUI2.nsh
!include LogicLib.nsh
!include x64.nsh
!include WinVer.nsh
!include nsDialogs.nsh

!ifndef VERSION
  !define VERSION 0.2.0
!endif
!ifndef SRC
  !error "pass /DSRC=<staging dir>"
!endif
!ifndef OUT
  !define OUT "Farpoint-Host-Setup-${VERSION}.exe"
!endif

!define UNINST_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\FarpointHost"
!define USBIP_KEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\{199505b0-b93d-4521-a8c7-897818e0205a}_is1"
!define VAC_SERVICE "SYSTEM\CurrentControlSet\Services\VirtualAudioCable_83ed7f0e"
!define VAC_URL "https://vac.muzychenko.net/en/download.htm"
!define CERT_NAME "Farpoint Test Signing"

Name "Farpoint host"
OutFile "${OUT}"
InstallDir "$PROGRAMFILES64\Farpoint"
RequestExecutionLevel admin
ManifestSupportedOS Win10
BrandingText "Farpoint ${VERSION}"
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "Farpoint host"
VIAddVersionKey "FileDescription" "Farpoint host setup"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "LegalCopyright" "Farpoint; includes usbip-win2 (BSD-2-Clause)"

Var Pairing        ; the pairing code text for the finish page
Var Warnings       ; problems found while the host was stopped (shown on the finish page, not in message boxes)
Var VacText        ; the VAC page's status label
Var VacOpen        ; its buttons
Var VacCheck

!define MUI_ABORTWARNING
!define MUI_WELCOMEPAGE_TEXT "This installs the Farpoint host: Farstation then shows this PC's desktop on its monitors, with its sound, microphone, webcam and USB devices.$\r$\n$\r$\nIt installs a virtual display driver and a Windows service, opens Farpoint's ports on private networks, and keeps the PC from sleeping on AC power.$\r$\n$\r$\nClick Next to continue."
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
Page custom VacPage VacLeave
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_TITLE "Farpoint host is installed"
!define MUI_FINISHPAGE_TEXT "$Pairing"
!define MUI_FINISHPAGE_TEXT_LARGE
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

; ------------------------------------------------------------------ checks

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "Farpoint needs 64-bit Windows."
    Abort
  ${EndIf}
  SetRegView 64
  ${IfNot} ${AtLeastBuild} 22000
    MessageBox MB_YESNO|MB_ICONEXCLAMATION "Farpoint is made for Windows 11; on this version the webcam won't work. Install anyway?" IDYES +2
    Abort
  ${EndIf}
FunctionEnd

Function un.onInit
  SetRegView 64
FunctionEnd

; ------------------------------------------------------------------ Virtual Audio Cable page

Function VacInstalled   ; leaves "1" on the stack if VAC's driver service exists, else "0"
  ClearErrors
  ReadRegDWORD $0 HKLM "${VAC_SERVICE}" "Start"
  ${If} ${Errors}
    Push "0"
  ${Else}
    Push "1"
  ${EndIf}
FunctionEnd

Function VacStatus
  Call VacInstalled
  Pop $0
  ${If} $0 == "1"
    ${NSD_SetText} $VacText "Virtual Audio Cable is installed. Farpoint will set it up (two cables) and use it for its speakers and microphone.$\r$\n$\r$\nClick Install to continue."
    EnableWindow $VacOpen 0
  ${Else}
    ${NSD_SetText} $VacText "Farpoint's speakers and microphone need Virtual Audio Cable (VAC), a separate program. It gives Windows a speaker and a microphone that never change, so games and Discord keep their sound when you switch headsets on Farstation.$\r$\n$\r$\n1.  Click 'Open the download page', download Virtual Audio Cable, unzip it and run setup64.exe.$\r$\n2.  The trial works fully but says 'trial' in the sound now and then after 30 minutes. A Home licence (about $$30, all PCs in the home) removes that: buy it on the same site.$\r$\n3.  Come back here and click 'Check again'.$\r$\n$\r$\nWithout it, sound still plays on Farstation, but there is no Farstation microphone."
    EnableWindow $VacOpen 1
  ${EndIf}
FunctionEnd

Function VacPage
  !insertmacro MUI_HEADER_TEXT "Sound and microphone" "Virtual Audio Cable"
  nsDialogs::Create 1018
  Pop $0
  ${NSD_CreateLabel} 0 0 100% 75% ""
  Pop $VacText
  ${NSD_CreateButton} 0 80% 45% 14u "Open the download page"
  Pop $VacOpen
  ${NSD_OnClick} $VacOpen VacOpenClick
  ${NSD_CreateButton} 50% 80% 30% 14u "Check again"
  Pop $VacCheck
  ${NSD_OnClick} $VacCheck VacStatus
  Call VacStatus
  nsDialogs::Show
FunctionEnd

Function VacOpenClick
  ExecShell "open" "${VAC_URL}"
FunctionEnd

Function VacLeave
  Call VacInstalled
  Pop $0
  ${If} $0 == "0"
    MessageBox MB_YESNO|MB_ICONQUESTION "Virtual Audio Cable isn't installed yet.$\r$\n$\r$\nContinue without it? Sound will still play on Farstation, but without the Farstation microphone. You can install it later and run this setup again." IDYES +2
    Abort
  ${EndIf}
FunctionEnd

; ------------------------------------------------------------------ install

!macro Run CMD
  nsExec::ExecToLog `${CMD}`
  Pop $0
!macroend

Section "Farpoint host" SecMain
  SetShellVarContext all
  SetOutPath "$INSTDIR"
  StrCpy $Warnings ""

  ; Run from a Farstation session, this setup's windows are only visible while the host runs: no question
  ; or message box between stopping the host and starting it again (problems go on the last page), and
  ; everything that doesn't need the host stopped happens before or after.

  ; The firewall rules are for private networks; a home network marked Public would block Farstation.
  ; The answer is the exit code (the number of Public networks): PowerShell's output can carry progress noise.
  nsExec::Exec `powershell -NoProfile -NonInteractive -Command "$$ProgressPreference = 'SilentlyContinue'; try { exit @(Get-NetConnectionProfile -ErrorAction Stop | Where-Object NetworkCategory -eq 'Public').Count } catch { exit 0 }"`
  Pop $0
  ${If} $0 != "0"
  ${AndIf} $0 != "error"
    MessageBox MB_YESNO|MB_ICONQUESTION "This PC's network is set to Public, where Farpoint's firewall rules don't apply and Farstation can't connect.$\r$\n$\r$\nSet it to Private (right for a home network)?" /SD IDNO IDNO public_kept
    !insertmacro Run `powershell -NoProfile -NonInteractive -Command "Get-NetConnectionProfile | Where-Object NetworkCategory -eq 'Public' | Set-NetConnectionProfile -NetworkCategory Private"`
    public_kept:
  ${EndIf}

  ; A safety net: should this setup stop or be closed before it starts the host again, the host starts
  ; anyway in two minutes (starting a running service changes nothing).
  ExecShell "" "$SYSDIR\cmd.exe" `/c ping -n 121 127.0.0.1 >nul & sc start FarpointHost >nul` SW_HIDE

  DetailPrint "Stopping the Farpoint host (if running)"
  !insertmacro Run `sc stop FarpointHost`
  Sleep 3000
  ; The camera DLL stays loaded in Windows' Frame Server while a camera app ran: stop it to replace the DLL.
  !insertmacro Run `sc stop FrameServerMonitor`
  !insertmacro Run `sc stop FrameServer`
  Sleep 1000

  DetailPrint "Copying files"
  File /r "${SRC}\dist\*.*"
  SetOutPath "$INSTDIR\driver"
  File "${SRC}\idd\farpoint_idd.inf"
  File "${SRC}\idd\farpoint_idd.dll"
  File "${SRC}\idd\farpoint_idd.cat"
  File "${SRC}\farpoint-test.cer"
  SetOutPath "$INSTDIR"
  File "${SRC}\LICENSE.txt"   ; GPL-3.0

  DetailPrint "Trusting the Farpoint driver certificate"
  !insertmacro Run `certutil -f -addstore Root "$INSTDIR\driver\farpoint-test.cer"`
  !insertmacro Run `certutil -f -addstore TrustedPublisher "$INSTDIR\driver\farpoint-test.cer"`

  DetailPrint "Installing the virtual display driver"
  !insertmacro Run `"$INSTDIR\farpoint-host.exe" --install-driver "$INSTDIR\driver\farpoint_idd.inf"`
  ${If} $0 != "0"
    StrCpy $Warnings "$Warnings$\r$\n$\r$\nThe virtual display driver could not be installed (see Show details). Farpoint can still stream this PC's own displays."
  ${EndIf}

  ClearErrors
  ReadRegStr $1 HKLM "${USBIP_KEY}" "DisplayVersion"
  ${If} ${Errors}
    DetailPrint "Installing usbip-win2 (remote USB)"
    File "/oname=$PLUGINSDIR\usbip-setup.exe" "${SRC}\usbip-setup.exe"
    ExecWait `"$PLUGINSDIR\usbip-setup.exe" /VERYSILENT /SUPPRESSMSGBOXES /NORESTART` $0
    DetailPrint "  usbip-win2 setup: $0"
    SetRebootFlag true
  ${Else}
    DetailPrint "usbip-win2 $1 is installed"
  ${EndIf}

  ; (with the host stopped: VAC restarts its driver to change the number of cables)
  Call VacInstalled
  Pop $1
  ${If} $1 == "1"
    DetailPrint "Setting up Virtual Audio Cable"
    !insertmacro Run `"$INSTDIR\farpoint-host.exe" --setup-vac`
  ${Else}
    DetailPrint "Virtual Audio Cable not installed: no Farstation microphone (run this setup again after installing it)"
  ${EndIf}

  ; The host key and pairing code first, by this one process: on a fresh install the service, started
  ; next, would otherwise create them at the same moment.
  nsExec::ExecToStack `"$INSTDIR\farpoint-host.exe" --pair-code`
  Pop $0
  Pop $1

  ; Host settings that updates keep (the service reads them at every host start); written only if missing.
  ; SetShellVarContext all (above): $APPDATA is ProgramData.
  IfFileExists "$APPDATA\Farpoint\host.conf" host_conf_done
    CreateDirectory "$APPDATA\Farpoint"
    FileOpen $2 "$APPDATA\Farpoint\host.conf" w
    FileWrite $2 "# Farpoint host settings: extra host arguments, one or more per line (restart the$\r$\n"
    FileWrite $2 "# Farpoint host service after editing: Services, or sc stop/start FarpointHost).$\r$\n"
    FileWrite $2 "#$\r$\n"
    FileWrite $2 "#   --console hdmi   a recovery console on the graphics card's HDMI port (or displayport, dvi,$\r$\n"
    FileWrite $2 "#                    vga): kept off the desktop while the virtual monitors are on it, back$\r$\n"
    FileWrite $2 "#                    when the host stops or keeps failing$\r$\n"
    FileWrite $2 "#   --keep-monitors auto|always|never   virtual monitors between sessions (default auto)$\r$\n"
    FileClose $2
  host_conf_done:

  DetailPrint "Installing and starting the Farpoint host service"
  !insertmacro Run `"$INSTDIR\farpoint-host.exe" --install-service`
  ${If} $0 != "0"
    DetailPrint "  not started; trying once more"
    Sleep 3000
    !insertmacro Run `sc start FarpointHost`
    nsExec::Exec `powershell -NoProfile -NonInteractive -Command "$$ProgressPreference = 'SilentlyContinue'; if ((Get-Service FarpointHost).Status -eq 'Running') { exit 0 } else { exit 1 }"`
    Pop $0
    ${If} $0 != "0"
      StrCpy $Warnings "$Warnings$\r$\n$\r$\nThe Farpoint host service did not start (see Show details). Restart the PC, or run this setup again."
    ${EndIf}
  ${EndIf}

  ; The host is back: the rest doesn't need it stopped.
  DetailPrint "Power: no sleep on AC power; Wake-on-LAN on wired adapters"
  !insertmacro Run `powercfg /change standby-timeout-ac 0`
  !insertmacro Run `powercfg /change hibernate-timeout-ac 0`
  !insertmacro Run `powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "Get-NetAdapter -Physical | Where-Object { $$_.MediaType -eq '802.3' } | ForEach-Object { Set-NetAdapterPowerManagement -Name $$_.Name -WakeOnMagicPacket Enabled -ErrorAction SilentlyContinue; powercfg /deviceenablewake $$_.InterfaceDescription; 'Wake-on-LAN: ' + $$_.Name }"`

  StrCpy $Pairing "Farstation can now connect to this PC.$\r$\n$\r$\nTo pair a Farstation, choose this PC in its list and enter the code:$\r$\n$\r$\n$1"
  IfRebootFlag 0 +2
    StrCpy $Pairing "$Pairing$\r$\nRemote USB starts working after Windows restarts."
  StrCmp $Warnings "" +2
    StrCpy $Pairing "$Pairing$\r$\n$\r$\nProblems:$Warnings"

  WriteUninstaller "$INSTDIR\uninstall.exe"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayName" "Farpoint host"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKLM "${UNINST_KEY}" "Publisher" "Farpoint"
  WriteRegStr HKLM "${UNINST_KEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${UNINST_KEY}" "DisplayIcon" "$INSTDIR\farpoint-host.exe"
  WriteRegStr HKLM "${UNINST_KEY}" "UninstallString" `"$INSTDIR\uninstall.exe"`
  WriteRegStr HKLM "${UNINST_KEY}" "QuietUninstallString" `"$INSTDIR\uninstall.exe" /S`
  WriteRegDWORD HKLM "${UNINST_KEY}" "NoModify" 1
  WriteRegDWORD HKLM "${UNINST_KEY}" "NoRepair" 1
SectionEnd

; ------------------------------------------------------------------ uninstall

Section "Uninstall"
  SetShellVarContext all
  DetailPrint "Removing the Farpoint host service and its firewall rules"
  !insertmacro Run `"$INSTDIR\farpoint-host.exe" --uninstall-service`
  DetailPrint "Removing the virtual display driver"
  !insertmacro Run `"$INSTDIR\farpoint-host.exe" --remove-driver`
  !insertmacro Run `powershell -NoProfile -Command "$$o = pnputil /enum-drivers | Out-String; [regex]::Matches($$o, 'Published Name:\s+(oem\d+\.inf)\s+Original Name:\s+farpoint_idd\.inf') | ForEach-Object { pnputil /delete-driver $$_.Groups[1].Value /uninstall }"`
  DetailPrint "Removing the virtual camera"
  !insertmacro Run `sc stop FrameServerMonitor`
  !insertmacro Run `sc stop FrameServer`
  !insertmacro Run `regsvr32 /u /s "$INSTDIR\farpoint_cam.dll"`
  DetailPrint "Removing the Farpoint driver certificate"
  !insertmacro Run `certutil -delstore TrustedPublisher "${CERT_NAME}"`
  !insertmacro Run `certutil -delstore Root "${CERT_NAME}"`

  Delete "$INSTDIR\uninstall.exe"
  RMDir /r "$INSTDIR"
  DeleteRegKey HKLM "${UNINST_KEY}"

  MessageBox MB_YESNO|MB_ICONQUESTION "Keep this PC's Farpoint pairing and settings (for a later reinstall)?" /SD IDYES IDYES keep
    RMDir /r "$APPDATA\Farpoint"   ; (all users: ProgramData)
  keep:
  DetailPrint "Left installed (separate programs, in Settings > Apps): Virtual Audio Cable, usbip-win2"
SectionEnd
