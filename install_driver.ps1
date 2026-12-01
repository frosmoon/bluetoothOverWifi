param(
    [string]$InfPath = "VirtualBth.inf"
)

$ErrorActionPreference = "Stop"

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = [Security.Principal.WindowsPrincipal]::new($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Write-Host "This script must be run as Administrator." -ForegroundColor Red
    exit 1
}

$FullInfPath = Resolve-Path $InfPath
if (-not (Test-Path $FullInfPath)) {
    Write-Host "Cannot find INF file: $InfPath" -ForegroundColor Red
    exit 1
}

# C# Code to handle root-enumerated device installation via SetupAPI
$Source = @"
using System;
using System.Runtime.InteropServices;
using System.Text;

public class SetupApi {
    [StructLayout(LayoutKind.Sequential)]
    public struct SP_DEVINFO_DATA {
        public int cbSize;
        public Guid ClassGuid;
        public int DevInst;
        public IntPtr Reserved;
    }

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Auto)]
    public static extern IntPtr SetupDiCreateDeviceInfoList(ref Guid ClassGuid, IntPtr hwndParent);

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Auto)]
    public static extern bool SetupDiCreateDeviceInfo(IntPtr DeviceInfoSet, string DeviceName, ref Guid ClassGuid, string DeviceDescription, IntPtr hwndParent, int CreationFlags, ref SP_DEVINFO_DATA DeviceInfoData);

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Auto)]
    public static extern bool SetupDiSetDeviceRegistryProperty(IntPtr DeviceInfoSet, ref SP_DEVINFO_DATA DeviceInfoData, int Property, byte[] PropertyBuffer, int PropertyBufferSize);

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Auto)]
    public static extern bool SetupDiCallClassInstaller(int InstallFunction, IntPtr DeviceInfoSet, ref SP_DEVINFO_DATA DeviceInfoData);

    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Auto)]
    public static extern bool SetupDiDestroyDeviceInfoList(IntPtr DeviceInfoSet);

    [DllImport("newdev.dll", SetLastError = true, CharSet = CharSet.Auto)]
    public static extern bool DiInstallDevice(IntPtr hwndParent, IntPtr DeviceInfoSet, ref SP_DEVINFO_DATA DeviceInfoData, IntPtr DriverInfoData, int Flags, out bool NeedReboot);

    public const int DICD_GENERATE_ID = 0x00000001;
    public const int SPDRP_HARDWAREID = 0x00000001;
    public const int DIF_REGISTERDEVICE = 0x00000019;
}
"@

Add-Type -TypeDefinition $Source

$ClassGuid = [Guid]"{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}" # Bluetooth Class
$HardwareId = "Root\VirtualBth"

Write-Host "Creating root-enumerated device '$HardwareId'..."

$DevInfoSet = [SetupApi]::SetupDiCreateDeviceInfoList([ref]$ClassGuid, [IntPtr]::Zero)
if ($DevInfoSet -eq -1) { throw "SetupDiCreateDeviceInfoList failed" }

try {
    $DevInfoData = New-Object SetupApi+SP_DEVINFO_DATA
    $DevInfoData.cbSize = [Marshal]::SizeOf($DevInfoData)

    if (-not [SetupApi]::SetupDiCreateDeviceInfo($DevInfoSet, "VirtualBth", [ref]$ClassGuid, $null, [IntPtr]::Zero, [SetupApi]::DICD_GENERATE_ID, [ref]$DevInfoData)) {
        throw "SetupDiCreateDeviceInfo failed"
    }

    $HwIdBytes = [Encoding]::Unicode.GetBytes("$HardwareId`0`0")
    if (-not [SetupApi]::SetupDiSetDeviceRegistryProperty($DevInfoSet, [ref]$DevInfoData, [SetupApi]::SPDRP_HARDWAREID, $HwIdBytes, $HwIdBytes.Length)) {
        throw "SetupDiSetDeviceRegistryProperty failed"
    }

    if (-not [SetupApi]::SetupDiCallClassInstaller([SetupApi]::DIF_REGISTERDEVICE, $DevInfoSet, [ref]$DevInfoData)) {
        throw "SetupDiCallClassInstaller failed"
    }

    Write-Host "Device created. Installing driver from INF..."
    
    $NeedReboot = $false
    if (-not [SetupApi]::DiInstallDevice([IntPtr]::Zero, $DevInfoSet, [ref]$DevInfoData, [IntPtr]::Zero, 0, [ref]$NeedReboot)) {
        $err = [System.Runtime.InteropServices.Marshal]::GetLastWin32Error()
        throw "DiInstallDevice failed with error code: $err. Make sure the driver is signed or testsigning is ON."
    }

    Write-Host "Driver installed successfully!" -ForegroundColor Green
    if ($NeedReboot) { Write-Host "A reboot may be required." -ForegroundColor Yellow }

} finally {
    [SetupApi]::SetupDiDestroyDeviceInfoList($DevInfoSet)
}
