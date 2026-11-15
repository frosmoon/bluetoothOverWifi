param(
    [Parameter(Mandatory = $true)][string]$WindowsIp,
    [string]$Adb = "adb",
    [string]$Python = "python"
)

$ErrorActionPreference = "Stop"
$ProjectDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$BridgeExe = Join-Path $ProjectDir "huawei_bt_bridge"
$BridgePy = Join-Path $ProjectDir "bridge_win.py"

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $args = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $MyInvocation.MyCommand.Path,
              "-WindowsIp", $WindowsIp, "-Adb", $Adb, "-Python", $Python)
    Start-Process powershell.exe -Verb RunAs -ArgumentList $args -WorkingDirectory $ProjectDir
    exit
}

if (-not (Test-Path $BridgeExe)) { throw "Missing $BridgeExe. Build huawei_bt_bridge for the phone ABI first." }
if (-not (Test-Path $BridgePy)) { throw "Missing $BridgePy" }

$ruleName = "BluetoothOverWifi TCP 9000"
if (-not (Get-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Action Allow -Protocol TCP -LocalPort 9000 -Profile Any | Out-Null
}

& $Adb get-state | Out-Null
if ($LASTEXITCODE -ne 0) { throw "ADB device unavailable; connect and authorize the phone first." }
$abi = (& $Adb shell getprop ro.product.cpu.abi).Trim()
Write-Host "Phone primary ABI: $abi"
Write-Host "Vendor library candidates and tty permissions:"
& $Adb shell "for f in /vendor/lib64/hw/libbt-vendor-hisi.so /vendor/lib/hw/libbt-vendor-hisi.so /system/lib64/hw/libbt-vendor-hisi.so /system/lib/hw/libbt-vendor-hisi.so; do if [ -e \`$f ]; then ls -l \`$f; od -An -t x1 -N 5 \`$f; fi; done; ls -l /dev/ttyAMA4"
if ($LASTEXITCODE -ne 0) { Write-Warning "Could not inspect library/UART paths; check the phone shell output." }
& $Adb push $BridgeExe /data/local/tmp/huawei_bt_bridge
if ($LASTEXITCODE -ne 0) { throw "adb push failed" }

# Stop Android's framework Bluetooth service before handing the UART to the vendor HAL.
if ($abi -eq "arm64-v8a") {
    $libraryPath = "/vendor/lib64:/vendor/lib64/hw:/system/lib64:/system/lib64/hw"
} elseif ($abi -eq "armeabi-v7a") {
    $libraryPath = "/vendor/lib:/vendor/lib/hw:/system/lib:/system/lib/hw"
} else {
    throw "Unsupported phone ABI '$abi'. Build the bridge for the phone's reported ABI first."
}
& $Adb shell "su -c 'service call bluetooth_manager 8; killall -9 com.android.bluetooth; chmod 755 /data/local/tmp/huawei_bt_bridge; export LD_LIBRARY_PATH=$libraryPath; nohup /data/local/tmp/huawei_bt_bridge $WindowsIp 9000 >/data/local/tmp/huawei_bt_bridge.log 2>&1 </dev/null &'"
if ($LASTEXITCODE -ne 0) { throw "Could not stop native Bluetooth or start the phone bridge" }

Write-Host "Starting Windows bridge as Administrator. Phone log: /data/local/tmp/huawei_bt_bridge.log"
& $Python $BridgePy
