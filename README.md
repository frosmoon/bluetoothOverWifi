# bluetoothOverWifi

## Runtime architecture

The phone is a Wi-Fi attached HCI controller. After its daemon is installed and
started, USB and ADB are not part of the runtime data path. The phone connects
to the Windows host on TCP port 9000; `bridge_win.py` listens on that port and
translates H4 packets to and from the `VirtualBthBridge` KMDF sideband IOCTLs.
The phone daemon exchanges those packets with the BCM4345C0 through the vendor
HAL and `/dev/ttyAMA4`.

ADB or SSH can be used for one-time deployment. The Windows runner itself does
not require ADB. Start it elevated with the host's Wi-Fi address:

```powershell
.\start_bridge.ps1 -WindowsIp 192.168.1.10
```

This assumes the phone daemon is already running, for example from a boot
script or Termux. To ask the runner to start an already installed daemon over
SSH, provide a reachable SSH target:

```powershell
.\start_bridge.ps1 -WindowsIp 192.168.1.10 -PhoneSshTarget user@192.168.1.20
```

`WindowsIp` must be reachable by the phone over Wi-Fi. The runner enables the
inbound Windows Firewall rule for TCP 9000 and starts the Windows listener.

