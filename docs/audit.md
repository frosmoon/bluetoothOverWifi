# Code Audit and Verification Status

## Fixed During Review

- Replaced single-call `recv()` assumptions with exact-length readers and H4 stream reassembly across the C and Python bridges so split TCP frames are never misparsed.
- Added explicit 64-bit Win32 `ctypes` signatures (`CreateFileW`, `DeviceIoControl`, `OVERLAPPED`) and distinct per-call `OVERLAPPED` events in `pc/bridge_win.py`.
- Modularized the Android bridge into `android/bt_bridge.c` with a versioned plugin ABI (`android/bt_backend.h`) and runtime `-f` loading (`android/backend_huawei.c`, `android/backend_libbt_vendor.c`, `android/backend_chardev.c`).
- Switched Windows (`pc/bridge_win.py -c <PHONE_IP>` and `pc/start_bridge.ps1`) to outbound TCP client mode with automatic reconnects and Win32 `SetConsoleCtrlHandler` shutdown, eliminating open listening ports on Windows.
- Fixed WDK version sorting and dynamic `KmdfLibraryVersion` patching in `driver/build_driver.ps1`.
- Restarted manual BTHX/bridge queues in `SetRadioPresent()`, held WDF object references across child-list updates, and deleted the control device on driver unload in `driver/Driver.c`.
- Added bounded integer and `inet_pton` validation to CLI arguments across the Linux and Android C tools, plus HCI ISO (`0x05`) framing support in `linux_bt_server.c` and `linux_bt_client.c`.

## Runtime Verification Status

- **Verified:** Windows 11 x64 WDK build, test-signing, PnP installation, and end-to-end HCI Reset, discovery, pairing, and OBEX file transfers with `android/bt_bridge.c` + `android/backend_huawei.c` (Huawei P9 Lite, HiSilicon Hi1102).
- **Verified:** Linux `/dev/vhci` host (`linux/linux_bt_client.c`) with BLE/BR-EDR scanning, SSP pairing, bonding, SDP/GATT, and OBEX transfers, plus Linux-to-Linux forwarding (`linux_bt_server.c` + `linux_bt_uart.c`).
- **Unverified:** `android/backend_libbt_vendor.c` and `android/backend_chardev.c` across additional SoCs; HCI ISO (`0x05`) traffic on Bluetooth 5.2+ controllers.

## Remaining Design and Security Caveats

- **Unauthenticated TCP transport:** `android/bt_bridge` (and `linux/linux_bt_client.c`) listen on TCP port `9000` with no authentication or encryption. Use only over a trusted LAN or mesh VPN (Tailscale, WireGuard, NetBird) and restrict port `9000` via VPN ACLs or firewall rules.
- **Test-signing requirement on Windows:** `driver/build_driver.ps1` signs with a local test certificate (`CN=VirtualBthTest`), which requires `bcdedit /set testsigning on` on target machines.
- **Kernel teardown stress-testing:** `driver/Driver.c` snapshots shared `WDFDEVICE`/`WDFQUEUE` handles under `g_Vbth.Lock` before purging outside the lock; run stress disconnect/unload cycles under Windows Driver Verifier before treating it as production-hardened.
