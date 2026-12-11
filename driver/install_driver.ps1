param(
    [string]$InfPath = "VirtualBth.inf"
)

$ErrorActionPreference = "Stop"

# --- Admin check ---
$identity  = [System.Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object System.Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([System.Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "This script must be run as Administrator." -ForegroundColor Red
    exit 1
}

# --- Resolve INF (prefer the package beside this installer) ---
$FullInfPath = $null
$candidates = @()
if ([System.IO.Path]::IsPathRooted($InfPath)) {
    $candidates += $InfPath
} else {
    $candidates += (Join-Path $PSScriptRoot $InfPath)
    $candidates += (Join-Path (Get-Location).Path $InfPath)
}
foreach ($candidate in $candidates) {
    if ($candidate -and (Test-Path -LiteralPath $candidate)) {
        $FullInfPath = (Resolve-Path -LiteralPath $candidate).Path
        break
    }
}
if (-not $FullInfPath) {
    Write-Host "Cannot find INF file: $InfPath" -ForegroundColor Red
    exit 1
}

$SysPath = Join-Path (Split-Path -Parent $FullInfPath) 'VirtualBth.sys'
if (-not (Test-Path -LiteralPath $SysPath)) {
    throw "Driver binary is missing beside the selected INF: $SysPath. Build the package first and run this installer from its package folder."
}

# Remove any previous root-enumerated adapter instances from this project so
# repeated installs do not leave stale or duplicate VirtualBth devices behind.
Write-Host "Removing previous VirtualBth device instances..."
$oldPackages = @(Get-CimInstance Win32_PnPSignedDriver -ErrorAction Stop | Where-Object {
    $_.DeviceID -like 'ROOT\VIRTUALBTH\*' -and $_.InfName -match '^oem\d+\.inf$'
} | Select-Object -ExpandProperty InfName -Unique)

$oldDevices = @(Get-PnpDevice -ErrorAction Stop | Where-Object {
    $_.InstanceId -like 'ROOT\VIRTUALBTH\*'
})
foreach ($oldDevice in $oldDevices) {
    Write-Host "  Removing $($oldDevice.InstanceId)..."
    & "$env:windir\System32\pnputil.exe" /remove-device $oldDevice.InstanceId
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to remove old VirtualBth device $($oldDevice.InstanceId) (pnputil exit $LASTEXITCODE)."
    }
}

# Remove previously staged packages for this project too. Removing only the
# devnode can leave Windows selecting an older package with the same hardware
# ID (for example, the old Bluetooth-class INF instead of the current System
# bus INF).
$RebootRequiredByCleanup = $false
foreach ($oldPackage in $oldPackages) {
    Write-Host "Removing previous driver package $oldPackage..."
    & "$env:windir\System32\pnputil.exe" /delete-driver $oldPackage /uninstall /force
    if ($LASTEXITCODE -eq 3010) {
        $RebootRequiredByCleanup = $true
    } elseif ($LASTEXITCODE -ne 0) {
        throw "Failed to remove old VirtualBth package $oldPackage (pnputil exit $LASTEXITCODE)."
    }
}

# --- P/Invoke ---
$Source = @"
using System;
using System.Runtime.InteropServices;

public class VBthSetupApi2 {
    [StructLayout(LayoutKind.Sequential)]
    public struct SP_DEVINFO_DATA {
        public int cbSize;
        public Guid ClassGuid;
        public int DevInst;
        public IntPtr Reserved;
    }

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid ClassGuid, IntPtr hwndParent);

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool SetupDiCreateDeviceInfo(IntPtr DeviceInfoSet, string DeviceName, ref Guid ClassGuid, string DeviceDescription, IntPtr hwndParent, int CreationFlags, ref SP_DEVINFO_DATA DeviceInfoData);

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool SetupDiSetDeviceRegistryProperty(IntPtr DeviceInfoSet, ref SP_DEVINFO_DATA DeviceInfoData, int Property, byte[] PropertyBuffer, int PropertyBufferSize);

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool SetupDiCallClassInstaller(int InstallFunction, IntPtr DeviceInfoSet, ref SP_DEVINFO_DATA DeviceInfoData);

    [DllImport("setupapi.dll", SetLastError = true)]
    public static extern bool SetupDiDestroyDeviceInfoList(IntPtr DeviceInfoSet);

    [DllImport("newdev.dll", SetLastError = true, CharSet = CharSet.Unicode, EntryPoint = "UpdateDriverForPlugAndPlayDevicesW")]
    public static extern bool UpdateDriverForPlugAndPlayDevices(IntPtr hwndParent, string HardwareId, string FullInfPath, int InstallFlags, out bool RebootRequired);

    // Reads the real Win32 error immediately after the call (PowerShell clobbers it otherwise)
    public static int UpdateDriver(string hwid, string inf, int flags, out bool reboot) {
        reboot = false;
        if (UpdateDriverForPlugAndPlayDevices(IntPtr.Zero, hwid, inf, flags, out reboot)) return 0;
        return Marshal.GetLastWin32Error();
    }

    public const int DIF_REMOVE            = 0x00000005;
    public const int DICD_GENERATE_ID      = 0x00000001;
    public const int SPDRP_HARDWAREID      = 0x00000001;
    public const int DIF_REGISTERDEVICE    = 0x00000019;
    public const int INSTALLFLAG_FORCE     = 0x00000001;
}
"@

if (-not ("VBthSetupApi2" -as [type])) { Add-Type -TypeDefinition $Source }

function Get-Win32Err { [System.Runtime.InteropServices.Marshal]::GetLastWin32Error() }

$ClassGuid  = [Guid]"{4d36e97d-e325-11ce-bfc1-08002be10318}"   # System class: this is the bus FDO
$HardwareId = "Root\VirtualBth"

Write-Host "Creating root-enumerated device '$HardwareId'..."

$DevInfoSet = [VBthSetupApi2]::SetupDiCreateDeviceInfoList([ref]$ClassGuid, [IntPtr]::Zero)
if ($DevInfoSet -eq [IntPtr](-1)) { throw "SetupDiCreateDeviceInfoList failed (err $(Get-Win32Err))" }

try {
    $DevInfoData = New-Object VBthSetupApi2+SP_DEVINFO_DATA
    $DevInfoData.cbSize = [System.Runtime.InteropServices.Marshal]::SizeOf($DevInfoData)

    if (-not [VBthSetupApi2]::SetupDiCreateDeviceInfo($DevInfoSet, "VirtualBth", [ref]$ClassGuid, $null, [IntPtr]::Zero, [VBthSetupApi2]::DICD_GENERATE_ID, [ref]$DevInfoData)) {
        throw "SetupDiCreateDeviceInfo failed (err $(Get-Win32Err))"
    }

    # REG_MULTI_SZ: string + 2 null terminators, UTF-16
    $HwIdBytes = [System.Text.Encoding]::Unicode.GetBytes($HardwareId + "`0`0")
    if (-not [VBthSetupApi2]::SetupDiSetDeviceRegistryProperty($DevInfoSet, [ref]$DevInfoData, [VBthSetupApi2]::SPDRP_HARDWAREID, $HwIdBytes, $HwIdBytes.Length)) {
        throw "SetupDiSetDeviceRegistryProperty failed (err $(Get-Win32Err))"
    }

    if (-not [VBthSetupApi2]::SetupDiCallClassInstaller([VBthSetupApi2]::DIF_REGISTERDEVICE, $DevInfoSet, [ref]$DevInfoData)) {
        throw "SetupDiCallClassInstaller(DIF_REGISTERDEVICE) failed (err $(Get-Win32Err))"
    }

    Write-Host "Device created. Installing driver from '$FullInfPath'..."

    $NeedReboot = $false
    $rc = [VBthSetupApi2]::UpdateDriver($HardwareId, $FullInfPath, [VBthSetupApi2]::INSTALLFLAG_FORCE, [ref]$NeedReboot)
    if ($rc -ne 0) {
        $hex = '0x{0:X8}' -f $rc
        Write-Host "UpdateDriverForPlugAndPlayDevices failed: error $rc ($hex)" -ForegroundColor Red
        Write-Host "--- setupapi.dev.log (relevant lines) ---" -ForegroundColor Yellow
        Get-Content C:\Windows\INF\setupapi.dev.log -Tail 300 -ErrorAction SilentlyContinue |
            Select-String -Pattern '!!!|E0000|VirtualBth|error|failed' | Select-Object -Last 40 | ForEach-Object { $_.Line }
        # cleanup: remove the device we registered so we don't leave a ghost
        [void][VBthSetupApi2]::SetupDiCallClassInstaller([VBthSetupApi2]::DIF_REMOVE, $DevInfoSet, [ref]$DevInfoData)
        throw "Driver install failed (error $rc / $hex). Device removed."
    }

    Write-Host "Driver installed successfully!" -ForegroundColor Green
    if ($NeedReboot -or $RebootRequiredByCleanup) { Write-Host "A reboot is required to finish replacing the driver." -ForegroundColor Yellow }

} finally {
    [void][VBthSetupApi2]::SetupDiDestroyDeviceInfoList($DevInfoSet)
}
