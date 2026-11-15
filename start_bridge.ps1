param(
    [Parameter(Mandatory = $true)][string]$WindowsIp,
    [string]$Python = "python",
    [string]$PhoneSshTarget,
    [string]$PhoneDaemonPath = "/data/local/tmp/huawei_bt_bridge"
)

$ErrorActionPreference = "Stop"
$ProjectDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$BridgePy = Join-Path $ProjectDir "bridge_win.py"

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $args = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $MyInvocation.MyCommand.Path,
              "-WindowsIp", $WindowsIp, "-Python", $Python, "-PhoneDaemonPath", $PhoneDaemonPath)
    if ($PhoneSshTarget) { $args += @("-PhoneSshTarget", $PhoneSshTarget) }
    Start-Process powershell.exe -Verb RunAs -ArgumentList $args -WorkingDirectory $ProjectDir
    exit
}

if (-not (Test-Path $BridgePy)) { throw "Missing $BridgePy" }
if (-not (Get-Command $Python -ErrorAction SilentlyContinue)) { throw "Python executable not found: $Python" }

$ruleName = "BluetoothOverWifi TCP 9000"
if (-not (Get-NetFirewallRule -DisplayName $ruleName -ErrorAction SilentlyContinue)) {
    New-NetFirewallRule -DisplayName $ruleName -Direction Inbound -Action Allow -Protocol TCP -LocalPort 9000 -Profile Any | Out-Null
}

# ADB is intentionally not used here. The phone connects to this listener over Wi-Fi.
# Optionally start an already installed phone daemon through SSH; otherwise it must
# already be running (for example from the phone's boot script or a Termux session).
if ($PhoneSshTarget) {
    if (-not (Get-Command ssh -ErrorAction SilentlyContinue)) { throw "OpenSSH client not found." }
    $remote = "su -c 'nohup $PhoneDaemonPath $WindowsIp 9000 >/data/local/tmp/huawei_bt_bridge.log 2>&1 </dev/null &'"
    Write-Host "Starting phone daemon over SSH at $PhoneSshTarget"
    & ssh $PhoneSshTarget $remote
    if ($LASTEXITCODE -ne 0) { throw "Could not start phone daemon over SSH." }
} else {
    Write-Host "Assuming phone daemon is already running and configured to connect to $WindowsIp`:9000."
}

Write-Host "Listening for the phone on TCP 9000. ADB is not needed at runtime."
& $Python $BridgePy
