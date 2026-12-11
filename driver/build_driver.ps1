# Builds VirtualBth.sys with plain cl/link (no WDK Visual Studio integration needed),
# generates the catalog, signs with a test cert. Output: pkg\ beside this script.
param([string]$KmdfVersion = "1.33")

$ErrorActionPreference = "Stop"

function Run($exe, $argList) {
    & $exe @argList
    if ($LASTEXITCODE -ne 0) { throw "$exe failed (exit $LASTEXITCODE)" }
}

# --- locate WDK ---
$kits = "${env:ProgramFiles(x86)}\Windows Kits\10"
$ver = Get-ChildItem "$kits\Include" -Directory |
    Where-Object { Test-Path "$($_.FullName)\km\ntddk.h" } |
    Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
if (-not $ver) { throw "WDK headers (km\ntddk.h) not found under $kits\Include. Install the WDK." }
$kmdf = $KmdfVersion
if (-not (Test-Path "$kits\Include\wdf\kmdf\$kmdf")) {
    $kmdf = Get-ChildItem "$kits\Include\wdf\kmdf" -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
    Write-Host "KMDF $KmdfVersion not found, using $kmdf" -ForegroundColor Yellow
}
$kmdfMajor, $kmdfMinor = $kmdf.Split('.')
Write-Host "WDK $ver, KMDF $kmdf"

# --- make sure cl/link are available ---
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -property installationPath
    $vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"
    if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found. Run this from a Developer PowerShell." }
    cmd /c "`"$vcvars`" >nul && set" | ForEach-Object {
        if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
    }
}

$obj = Join-Path $PSScriptRoot "build"
$pkg = Join-Path $PSScriptRoot "pkg"
$driverSource = Join-Path $PSScriptRoot "Driver.c"
$infSource = Join-Path $PSScriptRoot "VirtualBth.inf"
$installerSource = Join-Path $PSScriptRoot "install_driver.ps1"
New-Item -ItemType Directory -Force $obj, $pkg | Out-Null
Remove-Item "$pkg\*" -Force -ErrorAction SilentlyContinue

# --- compile ---
Write-Host "Compiling..."
Run cl.exe @(
    "/c","/nologo","/kernel","/O2","/GS","/Zi","/W3","/TC","/Gy","/Zp8","/Zc:wchar_t",
    "/D_WIN64","/D_AMD64_","/DAMD64","/DNDEBUG","/D_UNICODE","/DUNICODE",
    "/DKMDF_VERSION_MAJOR=$kmdfMajor","/DKMDF_VERSION_MINOR=$kmdfMinor",
    "/I$kits\Include\$ver\km","/I$kits\Include\$ver\km\crt","/I$kits\Include\$ver\shared","/I$kits\Include\wdf\kmdf\$kmdf",
    "/Fo$($obj)\","/Fd$(Join-Path $obj 'vc.pdb')",$driverSource)

# --- link ---
Write-Host "Linking..."
Run link.exe @(
    "/nologo","/OUT:$(Join-Path $pkg 'VirtualBth.sys')","/MACHINE:X64","/DRIVER","/SUBSYSTEM:NATIVE","/ENTRY:FxDriverEntry",
    "/NODEFAULTLIB","/RELEASE","/DEBUG","/PDB:$(Join-Path $obj 'VirtualBth.pdb')",
    "/LIBPATH:$kits\Lib\$ver\km\x64","/LIBPATH:$kits\Lib\wdf\kmdf\x64\$kmdf",
    (Join-Path $obj 'Driver.obj'),"ntoskrnl.lib","hal.lib","wdfldr.lib","wdfdriverentry.lib","BufferOverflowFastFailK.lib","wmilib.lib","wdmsec.lib")

# --- package ---
$packageInf = Join-Path $pkg 'VirtualBth.inf'
$infText = Get-Content $infSource -Raw
$infText = $infText -replace '(?m)^KmdfLibraryVersion\s*=\s*[^\r\n]+', "KmdfLibraryVersion = $kmdf"
Set-Content -Path $packageInf -Value $infText -Encoding Ascii
Copy-Item $installerSource $pkg
Write-Host "Creating catalog..."
Run "$kits\bin\$ver\x86\inf2cat.exe" @("/driver:$pkg","/os:10_X64")

# --- sign (test cert) ---
$cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq 'CN=VirtualBthTest' } | Select-Object -First 1
if (-not $cert) {
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=VirtualBthTest' -CertStoreLocation Cert:\CurrentUser\My
}
Write-Host "Signing..."
Run "$kits\bin\$ver\x64\signtool.exe" @("sign","/fd","SHA256","/sha1",$cert.Thumbprint,(Join-Path $pkg 'VirtualBth.cat'),(Join-Path $pkg 'VirtualBth.sys'))

# --- trust the test cert (needs admin) ---
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if ($isAdmin) {
    $cer = Join-Path $pkg "vbth.cer"
    Export-Certificate -Cert $cert -FilePath $cer | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null
    Write-Host "Test certificate trusted."
} else {
    Write-Host "Not admin: re-run as Administrator once so the test cert gets trusted." -ForegroundColor Yellow
}

Write-Host "`nDone. Package in $pkg :" -ForegroundColor Green
Get-ChildItem -LiteralPath $pkg | Format-Table Name, Length
Write-Host "Next: cd `"$pkg`" ; .\install_driver.ps1  (as Administrator)"
