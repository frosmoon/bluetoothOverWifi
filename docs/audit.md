# Code audit and verification status

## Fixed during review

- Replaced single-call `recv()` assumptions with exact-length readers across the C and Python bridges so split TCP frames are never misparsed.
- Added explicit 64-bit Win32 `ctypes` signatures (`CreateFileW`, `DeviceIoControl`, `OVERLAPPED`) and distinct per-call `OVERLAPPED` events in `pc/bridge_win.py`.
- Suppressed `SIGPIPE` on socket sends and converted cross-thread stop/session flags to atomics in `android/huawei_bt_bridge.c` and `android/j5_bt_bridge.c`.
- Fixed WDK version sorting and dynamic `KmdfLibraryVersion` patching in `driver/build_driver.ps1`.
- Added `-PhoneAddress` selection to `pc/start_bridge.ps1` for multihomed Windows hosts.
- Restarted manual BTHX/bridge queues in `SetRadioPresent()`, held WDF object references across child-list updates, and deleted the control device on driver unload in `driver/Driver.c`.
- Added bounded integer and `inet_pton` validation to CLI arguments across the Linux and Android C tools, plus HCI ISO (`0x05`) framing support in `linux_bt_server.c` and `linux_bt_client.c`.

## Runtime verification status

- **Verified:** Windows 11 x64 WDK build, test-signing, PnP installation, and end-to-end discovery, pairing, and OBEX file transfers with both `android/huawei_bt_bridge.c` and `android/j5_bt_bridge.c`.
- **Verified:** Linux `/dev/vhci` host (`linux/linux_bt_client.c`) with BLE/BR-EDR scanning, SSP pairing, bonding, SDP/GATT, and OBEX transfers, plus Linux-to-Linux forwarding (`linux_bt_server.c` + `linux_bt_uart.c`).
- **Unverified:** HCI ISO (`0x05`) traffic on Bluetooth 5.2+ controllers.

## Remaining design and security caveats

- **Unauthenticated TCP listener:** `pc/bridge_win.py` and `linux/linux_bt_client.c` listen on `0.0.0.0:9000` with no authentication or encryption. Use only on a trusted LAN or VPN (e.g. Tailscale) and remove the firewall rule when not in use.
- **Test-signing requirement on Windows:** `driver/build_driver.ps1` signs with a local test certificate (`CN=VirtualBthTest`), which requires `bcdedit /set testsigning on` on target machines.
- **Kernel teardown stress-testing:** `driver/Driver.c` snapshots shared `WDFDEVICE`/`WDFQUEUE` handles under `g_Vbth.Lock` before purging outside the lock; run stress disconnect/unload cycles under Windows Driver Verifier before treating it as production-hardened.
