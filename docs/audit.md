# Code Audit and Verification Status

## Fixed During Review

- Replaced single-call `recv()` assumptions with exact-length readers and H4 stream reassembly across the C and Python bridges so split TCP frames are never misparsed.
- Added explicit 64-bit Win32 `ctypes` signatures (`CreateFileW`, `DeviceIoControl`, `OVERLAPPED`) and distinct per-call `OVERLAPPED` events in `pc/bridge_win.py`.
- Modularized the Android bridge into `android/bt_bridge.c` with a versioned plugin ABI (`android/bt_backend.h`) and runtime `-f` loading (`android/backend_huawei.c`, `android/backend_libbt_vendor.c`, `android/backend_chardev.c`).
- Switched Windows (`pc/bridge_win.py -c <PHONE_IP>` and `pc/start_bridge.ps1`) to outbound TCP client mode with automatic reconnects and Win32 `SetConsoleCtrlHandler` shutdown, eliminating open listening ports on Windows.
- Fixed WDK version sorting and dynamic `KmdfLibraryVersion` patching in `driver/build_driver.ps1`.
- Restarted manual BTHX/bridge queues in `SetRadioPresent()`, held WDF object references across child-list updates, and deleted the control device on driver unload in `driver/Driver.c`.
- Added bounded integer and `inet_pton` validation to CLI arguments across the Linux and Android C tools, plus HCI ISO (`0x05`) framing support in `linux_bt_server.c` and `linux_bt_client.c`.
- Made the Android bridge accept the optional `BTMAC` address preface or plain H4 and support outbound TCP connect mode; added Linux VHCI client connect mode with passthrough or requested virtual address selection; and added a Linux physical-HCI listener mode that consumes `BTMAC` while retaining its physical address.
- Added Linux UART H4 bridge outbound connect mode so either peer can be the TCP listener.
- Kept the `/dev/vhci` adapter open across TCP disconnects in `linux_bt_client`, avoiding adapter removal/recreation during reconnect.
- Removed the Qualcomm backend's fallback that rewrote `HCI_Read_BD_ADDR` after controller programming failed. The backend now reports the failure so the Android bridge rejects that requested-address session rather than exposing a reported/on-air identity mismatch.

## Runtime Verification Status

- **Verified:** Windows 11 x64 WDK build, test-signing, PnP installation, and end-to-end HCI Reset, discovery, pairing, and OBEX file transfers with `android/bt_bridge.c` + `android/backend_huawei.c` (Huawei P9 Lite, HiSilicon Hi1102).
- **Verified:** Linux `/dev/vhci` host (`linux/linux_bt_client.c`) with BLE/BR-EDR scanning, SSP pairing, bonding, SDP/GATT, and OBEX transfers, plus Linux-to-Linux forwarding (`linux_bt_server.c` + `linux_bt_uart.c`).
- **Unverified:** `android/backend_libbt_vendor.c` and `android/backend_chardev.c` across additional SoCs; HCI ISO (`0x05`) traffic on Bluetooth 5.2+ controllers.
- **Unverified:** Linux VHCI client outbound connection to Android, including requested Bluetooth address handling on Android backends other than the documented Qualcomm-specific path.
- **Unverified:** Android outbound connection to Linux or Windows listeners. In v1 this direction uses the controller's current address because identity requests are one-sided.
- **Unverified:** Linux UART outbound connect mode and the reverse TCP direction for the physical-HCI/UART pairing.
- **Unverified:** Linux physical-HCI listener mode connected to the Windows outbound bridge; listener mode consumes a requested address but does not apply it to the physical controller.

## Remaining Design and Security Caveats

- **Unauthenticated TCP transport:** `android/bt_bridge` (and `linux/linux_bt_client.c`) listen on TCP port `9000` with no authentication or encryption. Use only over a trusted LAN or mesh VPN (Tailscale, WireGuard, NetBird) and restrict port `9000` via VPN ACLs or firewall rules.
- **Test-signing requirement on Windows:** `driver/build_driver.ps1` signs with a local test certificate (`CN=VirtualBthTest`), which requires `bcdedit /set testsigning on` on target machines.
- **Kernel teardown stress-testing:** `driver/Driver.c` snapshots shared `WDFDEVICE`/`WDFQUEUE` handles under `g_Vbth.Lock` before purging outside the lock; run stress disconnect/unload cycles under Windows Driver Verifier before treating it as production-hardened.
- **Bluetooth address provisioning is backend-specific:** the `BTMAC` preface carries a requested address, but each controller backend must support programming it. Linux physical-adapter forwarding does not apply this request.
