# First logon in the Farpoint Windows test guest (run by autounattend.xml from the answer-file drive):
# OpenSSH server with the guest key, firewall rules, no sleep. winguest.py waits for SSH, then
# installs MSYS2 (provision).
$ErrorActionPreference = 'Continue'
Start-Transcript -Path C:\farpoint-setup.log -Append

$cap = Get-WindowsCapability -Online | Where-Object Name -like 'OpenSSH.Server*' | Select-Object -First 1
if ($cap -and $cap.State -ne 'Installed') { Add-WindowsCapability -Online -Name $cap.Name }
Set-Service -Name sshd -StartupType Automatic
Start-Service sshd

# Administrators log in with keys from administrators_authorized_keys (owner-only ACL, or sshd ignores it).
$keys = 'C:\ProgramData\ssh\administrators_authorized_keys'
Copy-Item (Join-Path $PSScriptRoot 'authorized_keys') $keys -Force
icacls $keys /inheritance:r /grant 'Administrators:F' /grant 'SYSTEM:F'

Get-NetConnectionProfile | Set-NetConnectionProfile -NetworkCategory Private
New-NetFirewallRule -Name farpoint-guest-ssh -DisplayName 'SSH (Farpoint guest)' -Protocol TCP -LocalPort 22 -Action Allow -ErrorAction SilentlyContinue
New-NetFirewallRule -Name farpoint-tcp -DisplayName 'Farpoint control' -Protocol TCP -LocalPort 47100 -Action Allow -ErrorAction SilentlyContinue
New-NetFirewallRule -Name farpoint-udp -DisplayName 'Farpoint discovery' -Protocol UDP -LocalPort 47100 -Action Allow -ErrorAction SilentlyContinue

powercfg /change monitor-timeout-ac 0
powercfg /change standby-timeout-ac 0
powercfg /change hibernate-timeout-ac 0

New-Item -ItemType File -Force C:\farpoint-setup.done | Out-Null
Stop-Transcript
