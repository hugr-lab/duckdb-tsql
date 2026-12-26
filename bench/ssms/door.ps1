# DuckDB with this repository's build of the extension, serving a door on the VM itself, and a linked server to it, DUCK.
# door.zip has tsql.duckdb_extension, cert.pem, key.pem and door.sql. The password is made here and does not leave the VM
$ErrorActionPreference = 'Stop'; $ProgressPreference = 'SilentlyContinue'
$zip = 'C:\bench\duckdb.zip'; $dir = 'C:\bench\door'
Invoke-WebRequest https://github.com/duckdb/duckdb/releases/download/v2.0.1/duckdb-cli-windows-amd64.zip -OutFile $zip -UseBasicParsing
if ((Get-FileHash $zip).Hash -ne '9df372514a06e9edbdca294cc43fdfbfc4e80799c8292d0964239cfcbb8718cf') { throw 'another duckdb.zip' }
Stop-ScheduledTask door -ErrorAction SilentlyContinue; Get-Process duckdb -ErrorAction SilentlyContinue | Stop-Process -Force
New-Item -ItemType Directory -Force $dir | Out-Null
Expand-Archive $zip $dir -Force; Expand-Archive C:\bench\door.zip $dir -Force
$password = -join ((1..24) | ForEach-Object { '{0:x}' -f (Get-Random -Maximum 16) })
[IO.File]::WriteAllText("$dir\run.sql", (Get-Content "$dir\door.sql" -Raw -Encoding utf8).Replace('__PASSWORD__', $password))
# the CLI ends with its input: ping keeps it open
'(type run.sql & ping -n 20000 127.0.0.1 >nul) | duckdb.exe -unsigned -batch > door.log 2>&1' | Set-Content "$dir\door.cmd" -Encoding ascii
$action = New-ScheduledTaskAction cmd.exe '/c door.cmd' -WorkingDirectory $dir
Register-ScheduledTask door -Action $action -User 'NT AUTHORITY\SYSTEM' -Force | Out-Null
Start-ScheduledTask door
for ($i = 0; $i -lt 40 -and -not (Get-NetTCPConnection -LocalPort 14330 -State Listen -ErrorAction SilentlyContinue); $i++) { Start-Sleep 1 }
(Get-Content "$dir\door.log" -Raw).Replace($password, '***')
# SQL Server is still starting after a restart of the VM
for ($i = 0; $i -lt 60; $i++) { sqlcmd -E -S . -C -l 2 -Q 'SELECT 1' 2>&1 | Out-Null; if ($LASTEXITCODE -eq 0) { break }; Start-Sleep 2 }
$env:DOOR_PASSWORD = $password; $env:DOOR = '127.0.0.1,14330'
sqlcmd -E -S . -C -b -I -W -f 65001 -i C:\bench\duck.sql -o C:\bench\out\duck.txt; "duck.sql $LASTEXITCODE"
