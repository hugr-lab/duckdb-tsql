# SSMS from Microsoft's bootstrapper, without a window
$ErrorActionPreference = 'Stop'; $ProgressPreference = 'SilentlyContinue'
$exe = 'C:\Program Files\Microsoft SQL Server Management Studio 22\Release\Common7\IDE\SSMS.exe'
if (-not (Test-Path $exe)) {
  New-Item -ItemType Directory -Force C:\bench | Out-Null
  Invoke-WebRequest https://aka.ms/ssms/22/release/vs_SSMS.exe -OutFile C:\bench\vs_SSMS.exe
  $sign = Get-AuthenticodeSignature C:\bench\vs_SSMS.exe
  if ($sign.Status -ne 'Valid' -or $sign.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') { throw 'the signature of vs_SSMS.exe is not Microsoft''s' }
  $p = Start-Process C:\bench\vs_SSMS.exe '--quiet --norestart --wait' -Wait -PassThru
  "installer: $($p.ExitCode)"
}
(Get-Item $exe).VersionInfo.ProductVersion
