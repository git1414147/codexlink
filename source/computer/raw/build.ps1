param([string]$Go='go',[string]$Go7='go1.20.14',[string]$Python='python')
$ErrorActionPreference='Stop'
Set-Location $PSScriptRoot
$env:CGO_ENABLED='0'
foreach($target in 'windows/386','linux/amd64','linux/arm64','darwin/amd64','darwin/arm64'){
    $env:GOOS,$env:GOARCH=$target.Split('/')
    & $Go build -trimpath -ldflags '-s -w' -o "$env:GOOS-$env:GOARCH.bin" .
    if($LASTEXITCODE){exit 1}
}
& $Python build-hosts.py
& $Python build-native.py
Set-Location native
$env:GOOS='windows'
$env:GOARCH='386'
& $Go build -trimpath -ldflags '-s -w -H=windowsgui' -o ../SETUP.EXE .
if($LASTEXITCODE){exit 1}
& $Go7 build -tags screenonly -trimpath -ldflags '-s -w -H=windowsgui' -o ../WIN7.EXE .
if($LASTEXITCODE){exit 1}
Set-Location ..
& $Python build-native.py

