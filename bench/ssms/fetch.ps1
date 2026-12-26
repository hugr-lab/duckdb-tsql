# Takes files from the container to C:\bench: fetch.ps1 -Url <what files_url gives> -Names a,b
param([string]$Url, [string]$Names)
$ProgressPreference = 'SilentlyContinue'; $Url = $Url.PadRight([Math]::Ceiling($Url.Length / 4) * 4, '=')
$base, $sas = [Text.Encoding]::ASCII.GetString([Convert]::FromBase64String($Url)) -split '\|', 2
New-Item -ItemType Directory -Force C:\bench\out | Out-Null
foreach ($name in $Names -split ',') { Invoke-WebRequest "$base/${name}?$sas" -OutFile "C:\bench\$name" -UseBasicParsing; "$name $((Get-Item "C:\bench\$name").Length)" }
