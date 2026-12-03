param(
    [string]$Python = "python"
)

$ErrorActionPreference = "Stop"
$ProjectDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$BridgePy = Join-Path $ProjectDir "bridge_win.py"

# Check for Admin
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "Elevating to Administrator..." -ForegroundColor Yellow
    Start-Process powershell.exe -Verb RunAs -ArgumentList @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $MyInvocation.MyCommand.Path, "-Python", $Python) -WorkingDirectory $ProjectDir
    exit
}

if (-not (Test-Path $BridgePy)) { throw "Missing $BridgePy" }

# Firewall rule
$ruleName = "BluetoothOverWifi TCP 9000"
if (-not (Get-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue)) {
    Write-Host "Adding Firewall rule..." -ForegroundColor Gray
    New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Action Allow -Protocol TCP -LocalPort 9000 -Profile Any | Out-Null
}

$ip = (Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.InterfaceAlias -notlike "*Loopback*" -and $_.IPv4Address -notlike "169.254.*" } | Select-Object -First 1).IPv4Address

Write-Host "========================================" -ForegroundColor Cyan
Write-Host "   Bluetooth Over Wifi - PC Bridge" -ForegroundColor Cyan
Write-Host "========================================" -ForegroundColor Cyan
Write-Host "1. Ensure the driver is installed (run .\install_driver.ps1)"
Write-Host "2. In Termux, install ndk-multilib and compile for 32-bit ARM (see README.md)."
Write-Host ('3. On the rooted phone, run: su -c "service call bluetooth_manager 8; killall -9 com.android.bluetooth 2>/dev/null; sleep 1; LD_LIBRARY_PATH=/vendor/lib:/vendor/lib/hw:/system/lib:/system/lib/hw ./huawei_bt_bridge {0} 9000"' -f $ip)
Write-Host "========================================"
Write-Host "Waiting for phone connection on $ip`:9000..."

& $Python $BridgePy
