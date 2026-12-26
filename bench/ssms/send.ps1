# Sends C:\bench\out as out.zip to the container
param([string]$Url)
$ProgressPreference = 'SilentlyContinue'; $Url = $Url.PadRight([Math]::Ceiling($Url.Length / 4) * 4, '=')
$base, $sas = [Text.Encoding]::ASCII.GetString([Convert]::FromBase64String($Url)) -split '\|', 2
Remove-Item C:\bench\out.zip, C:\bench\copy -Recurse -Force -ErrorAction SilentlyContinue
Copy-Item C:\bench\out C:\bench\copy -Recurse; Compress-Archive C:\bench\copy\* C:\bench\out.zip
Invoke-WebRequest "$base/out.zip?$sas" -Method Put -InFile C:\bench\out.zip -Headers @{'x-ms-blob-type' = 'BlockBlob'} -UseBasicParsing | Out-Null
"sent $((Get-Item C:\bench\out.zip).Length)"
