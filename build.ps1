# Windows PowerShell 5.1 / PowerShell 7. Offline build, no elevation needed.
[CmdletBinding()]
param([string]$WorkDir = (Join-Path ([IO.Path]::GetTempPath()) 'PongoTerm-build'))
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (!(Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio Installer (vswhere.exe) not found.' }
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$vs) { throw 'Install Visual Studio C++ x64 tools and Windows SDK.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
if (!(Test-Path -LiteralPath $vcvars)) { throw "Missing $vcvars" }
$hashes = @{
    'libusb.h'       = 'A61260AB145B051B86DF2B0575956F01810190ABE2C7DF6ACA831C33BDC8082C'
    'libusb-1.0.lib' = '758F11471AE1222A64CC2F14DA1644A14E9D6884EF14E805E9446B0F8FEDDD3E'
    'libusb-1.0.dll' = '5BD409849825009B6FE25861A6147F76D256AAB248F07049D78387E3BFF12D94'
}
foreach ($name in $hashes.Keys) {
    $file = Join-Path $root "libusb\$name"
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $hashes[$name]) {
        throw "libusb 1.0.30 SHA-256 mismatch: $name"
    }
}
$stage = Join-Path $WorkDir ([guid]::NewGuid().ToString('N').Substring(0,12))
$stage = (New-Item -ItemType Directory -Force -Path $stage).FullName
Push-Location -LiteralPath $root
try {
    Copy-Item -LiteralPath 'libusb\libusb-1.0.dll' -Destination $stage
    $cmd = 'call "' + $vcvars + '" >nul && cl.exe /Fo"' + $stage + '\pongoterm.obj" /Fe"' + $stage + '\pongoterm.exe" @src\msvc.rsp'
    & "$env:SystemRoot\System32\cmd.exe" /d /v:off /c $cmd
    if ($LASTEXITCODE -ne 0) { throw "MSVC failed ($LASTEXITCODE)." }
    & "$stage\pongoterm.exe" --help
    if ($LASTEXITCODE -ne 0) { throw "Startup failed ($LASTEXITCODE)." }
    foreach ($name in @('libusb-1.0.dll','pongoterm.exe')) {
        $dest = Join-Path $root $name
        $src = Join-Path $stage $name
        if (!(Test-Path -LiteralPath $dest) -or ((Get-FileHash -LiteralPath $dest).Hash -ne (Get-FileHash -LiteralPath $src).Hash)) {
            Copy-Item -LiteralPath $src -Destination $dest -Force
        }
    }
    Write-Host "Built $root\pongoterm.exe"
    Write-Host "SHA256 $((Get-FileHash -LiteralPath "$root\pongoterm.exe").Hash)"
}
finally {
    Pop-Location
    foreach ($name in @('pongoterm.obj','pongoterm.exe','libusb-1.0.dll')) {
        $item = Join-Path $stage $name
        if (Test-Path -LiteralPath $item) { Remove-Item -LiteralPath $item -Force }
    }
    if (!(Get-ChildItem -LiteralPath $stage -Force)) { Remove-Item -LiteralPath $stage }
}
