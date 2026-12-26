# The user logs in by itself, so that there is a desktop SSMS can open in; the VM is restarted for it
param([string]$User, [string]$Password)
$key = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
Set-ItemProperty $key AutoAdminLogon 1; Set-ItemProperty $key DefaultUserName $User
Set-ItemProperty $key DefaultPassword $Password; Set-ItemProperty $key DefaultDomainName $env:COMPUTERNAME
New-Item -ItemType Directory -Force C:\bench\out | Out-Null
icacls C:\bench /grant "${User}:(OI)(CI)F" 'NT SERVICE\MSSQLSERVER:(OI)(CI)F' /q | Out-Null
powercfg /change monitor-timeout-ac 0
# Windows's own question about diagnostic data would cover the desktop at the first login
$oobe = 'HKLM:\SOFTWARE\Policies\Microsoft\Windows\OOBE'
New-Item -Force $oobe | Out-Null; Set-ItemProperty $oobe DisablePrivacyExperience 1 -Type DWord
Set-ItemProperty HKLM:\SOFTWARE\Policies\Microsoft\Windows\Personalization NoLockScreen 1 -ErrorAction SilentlyContinue
Get-ScheduledTask ServerManager -ErrorAction SilentlyContinue | Disable-ScheduledTask | Out-Null
# the image has no administrator but sa: in single-user mode an administrator of the machine may make one
Stop-Service MSSQLSERVER -Force
net start MSSQLSERVER /mSQLCMD | Out-Null
Start-Sleep 5
foreach ($login in "$env:COMPUTERNAME\$User", 'NT AUTHORITY\SYSTEM') {
  sqlcmd -E -S . -C -b -Q "IF SUSER_ID('$login') IS NULL CREATE LOGIN [$login] FROM WINDOWS; ALTER SERVER ROLE sysadmin ADD MEMBER [$login]"
}
net stop MSSQLSERVER | Out-Null; net start MSSQLSERVER | Out-Null
sqlcmd -E -S . -C -W -h -1 -Q "SET NOCOUNT ON; SELECT name FROM sys.server_principals WHERE IS_SRVROLEMEMBER('sysadmin', name) = 1"
'ready for a restart'
