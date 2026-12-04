param(
    [string]$Python = "python",
    [string]$PhoneAddress
)

$ErrorActionPreference = "Stop"
$ProjectDir = $PSScriptRoot
$RepoDir = Split-Path -Parent $ProjectDir
$BridgePy = Join-Path $ProjectDir "bridge_win.py"
$DriverInstaller = Join-Path $RepoDir "driver\install_driver.ps1"
$ReadmePath = Join-Path $RepoDir "README.md"

# Check for Admin
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "Elevating to Administrator..." -ForegroundColor Yellow
    $arguments = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "`"$PSCommandPath`"", "-Python", "`"$Python`"")
    if ($PhoneAddress) { $arguments += @("-PhoneAddress", $PhoneAddress) }
    Start-Process powershell.exe -Verb RunAs -ArgumentList $arguments -WorkingDirectory $ProjectDir
    exit
}

if (-not (Test-Path $BridgePy)) { throw "Missing $BridgePy" }

$addresses = @(Get-NetIPAddress -AddressFamily IPv4 -AddressState Preferred |
    Where-Object {
        $_.InterfaceAlias -notlike "*Loopback*" -and
        $_.IPAddress -notlike "127.*" -and
        $_.IPAddress -notlike "169.254.*" -and
        -not $_.SkipAsSource
    })

if ($PhoneAddress) {
    $match = $addresses | Where-Object { $_.IPAddress -eq $PhoneAddress } | Select-Object -First 1
    if (-not $match) { throw "PhoneAddress '$PhoneAddress' is not an active, usable local IPv4 address." }
    $ip = $match.IPAddress
} elseif ($addresses.Count -eq 1) {
    $ip = $addresses[0].IPAddress
} else {
    $candidates = ($addresses | ForEach-Object { "  $($_.IPAddress) ($($_.InterfaceAlias))" }) -join "`n"
    throw "Choose the address reachable from the phone and rerun with -PhoneAddress. Candidates:`n$candidates"
}

# Firewall rule
$ruleName = "BluetoothOverWifi TCP 9000"
if (-not (Get-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue)) {
    Write-Host "Adding Firewall rule..." -ForegroundColor Gray
    New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Action Allow -Protocol TCP -LocalPort 9000 -Profile Any | Out-Null
}

Write-Host "========================================" -ForegroundColor Cyan
Write-Host "   Bluetooth Over Wifi - PC Bridge" -ForegroundColor Cyan
Write-Host "========================================" -ForegroundColor Cyan
Write-Host "1. Ensure the driver is installed (run '$DriverInstaller' as Administrator)."
Write-Host "2. In Termux, install ndk-multilib and compile for 32-bit ARM (see '$ReadmePath')."
Write-Host "3. On the rooted phone, run: su -c \"service call bluetooth_manager 8; killall -9 com.android.bluetooth 2>/dev/null; sleep 1; LD_LIBRARY_PATH=/vendor/lib:/vendor/lib/hw:/system/lib:/system/lib/hw ./huawei_bt_bridge {0} 9000\"" -f $ip
Write-Host "========================================"
Write-Host "Waiting for phone connection on $ip`:9000..."

& $Python $BridgePy
