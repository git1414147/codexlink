$ErrorActionPreference='Stop'
Set-Location $PSScriptRoot
$driver=(Get-ChildItem "$env:windir/System32/DriverStore/FileRepository" -Directory -Filter 'input.inf_*' | Where-Object {Test-Path (Join-Path $_.FullName 'hidusb.sys')} | Select-Object -First 1)
if(!$driver){throw 'Source inbox HID package missing'}
$files=@('input.inf','hidusb.sys','hidparse.sys','hidclass.sys')
foreach($f in $files){$sig=Get-AuthenticodeSignature (Join-Path $driver.FullName $f);if($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'Microsoft'){throw "Signature check failed for $f"}}
$ddf=@('.OPTION EXPLICIT','.Set CabinetNameTemplate=HID.CAB','.Set DiskDirectory1=.','.Set Cabinet=on','.Set Compress=on','.Set CompressionType=MSZIP','.Set InfFileName=NUL','.Set RptFileName=NUL')
$ddf+=$files | ForEach-Object {'"'+(Join-Path $driver.FullName $_)+'" '+$_}
$ddf | Set-Content -Encoding ascii driver.ddf
& makecab.exe /F driver.ddf
if($LASTEXITCODE){exit 1}
$v=Get-ItemProperty 'HKLM:/SOFTWARE/Microsoft/Windows NT/CurrentVersion'
$hash=(Get-FileHash HID.CAB).Hash.ToLowerInvariant()
$arch=if($env:PROCESSOR_ARCHITEW6432){$env:PROCESSOR_ARCHITEW6432}else{$env:PROCESSOR_ARCHITECTURE}
@("package main","const packBuild = `"$($v.CurrentBuildNumber)`"","const packUBR = $($v.UBR)","const packArch = `"$arch`"","const packHash = `"$hash`"") |Set-Content -Encoding ascii pack_windows.go

