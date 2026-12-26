# Runs walk.ps1 in the desktop of the logged-in user: run.ps1 -User bench -Most 40, or -Arguments -Look, or -Arguments "-Linked,DUCK"
param([string]$User, [string]$Arguments = '', [int]$Most = 900)
$action = New-ScheduledTaskAction powershell.exe "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File C:\bench\walk.ps1 -Most $Most $($Arguments -replace ',', ' ')"
$who = New-ScheduledTaskPrincipal -UserId "$env:COMPUTERNAME\$User" -LogonType Interactive -RunLevel Highest
Register-ScheduledTask walk -Action $action -Principal $who -Force | Out-Null
Start-ScheduledTask walk
Start-Sleep 5; "task: $((Get-ScheduledTask walk).State)"; quser 2>&1 | Out-String
