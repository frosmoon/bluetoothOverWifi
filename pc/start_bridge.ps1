param(
    [string]$Python = "python",
    [string]$PhoneAddress,
    [switch]$Listen,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$RemainingArgs
)

$ErrorActionPreference = "Stop"
$ProjectDir =$PSScriptRoot
$RepoDir = Split-Path -Parent$ProjectDir
$BridgePy = Join-Path$ProjectDir "bridge_win.py"
$DriverInstaller = Join-Path$RepoDir "driver\install_driver.ps1"

# Check for Admin
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "Elevating to Administrator..." -ForegroundColor Yellow
    $arguments = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-Python", "`"$Python`"")
    if ($PhoneAddress) { $arguments += @("-PhoneAddress", $PhoneAddress) }
    if ($Listen) {$arguments += "-Listen" }
    if ($RemainingArgs) { $arguments +=$RemainingArgs }
    Start-Process powershell.exe -Verb RunAs -ArgumentList $arguments -WorkingDirectory$ProjectDir
    exit
}

if (-not (Test-Path $BridgePy)) { throw "Missing $BridgePy" }

if (-not $Listen -and -not $PhoneAddress) {$PhoneAddress = (Read-Host "Enter phone IP address (e.g. 100.65.144.106)").Trim()
    if (-not $PhoneAddress) {
        throw "PhoneAddress is required unless -Listen is specified."
    }
}

Write-Host "========================================" -ForegroundColor Cyan
Write-Host "   Bluetooth Over Wifi - PC Bridge" -ForegroundColor Cyan
Write-Host "========================================" -ForegroundColor Cyan
Write-Host "1. Ensure the driver is installed (run '$DriverInstaller' as Administrator)."
Write-Host "2. On the rooted phone, stop Android BT and start bt_bridge:"
Write-Host "   su -c `"svc bluetooth disable; service call bluetooth_manager 8; killall -9 com.android.bluetooth 2>/dev/null; ./bt_bridge -f backend_huawei.c`""
Write-Host "========================================"

if ($Listen) {
    Write-Host "Listening on 0.0.0.0:9000 (legacy inbound mode)..."
    & $Python$BridgePy @RemainingArgs
} else {
    Write-Host "Connecting to phone at ${PhoneAddress}:9000 (outbound mode, no inbound ports opened)..."
    & $Python $BridgePy -c$PhoneAddress @RemainingArgs
}
