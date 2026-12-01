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

# --- Resolve INF (try cwd, then script folder) ---
$FullInfPath = $null
foreach ($candidate in @($InfPath, (Join-Path $PSScriptRoot $InfPath))) {
    if ($candidate -and (Test-Path -LiteralPath $candidate)) {
        $FullInfPath = (Resolve-Path -LiteralPath $candidate).Path
        break
    }
}
if (-not $FullInfPath) {
    Write-Host "Cannot find INF file: $InfPath" -ForegroundColor Red
    exit 1
}

# --- P/Invoke ---
$Source = @"
using System;
using System.Runtime.InteropServices;

public class VBthSetupApi {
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

    public const int DICD_GENERATE_ID      = 0x00000001;
    public const int SPDRP_HARDWAREID      = 0x00000001;
    public const int DIF_REGISTERDEVICE    = 0x00000019;
    public const int INSTALLFLAG_FORCE     = 0x00000001;
}
"@

if (-not ("VBthSetupApi" -as [type])) { Add-Type -TypeDefinition $Source }

function Get-Win32Err { [System.Runtime.InteropServices.Marshal]::GetLastWin32Error() }

$ClassGuid  = [Guid]"{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}"   # Bluetooth class
$HardwareId = "Root\VirtualBth"

Write-Host "Creating root-enumerated device '$HardwareId'..."

$DevInfoSet = [VBthSetupApi]::SetupDiCreateDeviceInfoList([ref]$ClassGuid, [IntPtr]::Zero)
if ($DevInfoSet -eq [IntPtr](-1)) { throw "SetupDiCreateDeviceInfoList failed (err $(Get-Win32Err))" }

try {
    $DevInfoData = New-Object VBthSetupApi+SP_DEVINFO_DATA
    $DevInfoData.cbSize = [System.Runtime.InteropServices.Marshal]::SizeOf($DevInfoData)

    if (-not [VBthSetupApi]::SetupDiCreateDeviceInfo($DevInfoSet, "VirtualBth", [ref]$ClassGuid, $null, [IntPtr]::Zero, [VBthSetupApi]::DICD_GENERATE_ID, [ref]$DevInfoData)) {
        throw "SetupDiCreateDeviceInfo failed (err $(Get-Win32Err))"
    }

    # REG_MULTI_SZ: string + 2 null terminators, UTF-16
    $HwIdBytes = [System.Text.Encoding]::Unicode.GetBytes($HardwareId + "`0`0")
    if (-not [VBthSetupApi]::SetupDiSetDeviceRegistryProperty($DevInfoSet, [ref]$DevInfoData, [VBthSetupApi]::SPDRP_HARDWAREID, $HwIdBytes, $HwIdBytes.Length)) {
        throw "SetupDiSetDeviceRegistryProperty failed (err $(Get-Win32Err))"
    }

    if (-not [VBthSetupApi]::SetupDiCallClassInstaller([VBthSetupApi]::DIF_REGISTERDEVICE, $DevInfoSet, [ref]$DevInfoData)) {
        throw "SetupDiCallClassInstaller(DIF_REGISTERDEVICE) failed (err $(Get-Win32Err))"
    }

    Write-Host "Device created. Installing driver from '$FullInfPath'..."

    $NeedReboot = $false
    if (-not [VBthSetupApi]::UpdateDriverForPlugAndPlayDevices([IntPtr]::Zero, $HardwareId, $FullInfPath, [VBthSetupApi]::INSTALLFLAG_FORCE, [ref]$NeedReboot)) {
        $err = Get-Win32Err
        throw "UpdateDriverForPlugAndPlayDevices failed with error code: $err. Make sure the driver is signed or testsigning is ON."
    }

    Write-Host "Driver installed successfully!" -ForegroundColor Green
    if ($NeedReboot) { Write-Host "A reboot may be required." -ForegroundColor Yellow }

} finally {
    [void][VBthSetupApi]::SetupDiDestroyDeviceInfoList($DevInfoSet)
}