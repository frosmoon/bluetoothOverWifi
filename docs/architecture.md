# Architecture and Component Map

## Maintained Windows-to-Android Flow

1. `android/bt_bridge.c` dynamically loads a device backend plugin (`android/backend_huawei.c`, `android/backend_libbt_vendor.c`, or `android/backend_chardev.c`) via `bt_backend_entry()`, initializes the controller, and listens on TCP port `9000` with H4 frame reassembly.

2. `pc/bridge_win.py -c <PHONE_IP>` connects outbound as a TCP client to the phone on port `9000` (automatically reconnecting when the phone daemon restarts) and translates raw H4 packets to and from the KMDF driver's private control-device IOCTL format. It creates a session per TCP connection and enables the virtual radio before parking reads.

3. `driver/Driver.c` exposes a control device (`\\.\VirtualBthBridge`) to the Python bridge and enumerates a Bluetooth child PDO (`MS_BTHX_BTHMINI`) for Windows' `BthPort` stack.

The socket is unauthenticated and unencrypted and assumes a trusted network (LAN or mesh VPN). Windows exposes zero inbound listening ports in `-c` client mode. Bluetooth audio/SCO forwarding is not implemented.

## Other Files

- `linux/linux_bt_client.c` creates a local virtual HCI adapter (`hci0`) via `/dev/vhci` and speaks the same raw H4-over-TCP framing as the Windows bridge.
- `linux/linux_bt_server.c` binds an existing physical `hciX` adapter via `HCI_CHANNEL_USER` and forwards raw H4 frames over TCP to `linux/linux_bt_client.c` or `linux/linux_bt_uart.c` (PTY + `N_HCI` UART line discipline).
- The Linux server/client parsers support H4 command, ACL, SCO, and ISO packet types.
- `driver/VirtualBth.vcxproj` is the Visual Studio KMDF project.
- `driver/build_driver.ps1` provides a standalone `cl`/`link`/`inf2cat`/`signtool` packaging flow.

## Important Ownership Boundaries

- **`android/backend_*.c`** owns vendor library initialization, firmware patch loading, and reading/writing H4 frames to the hardware transport.
- **`android/bt_bridge.c`** owns plugin loading/compilation, TCP listener lifecycle, and H4 stream reassembly.
- **`pc/bridge_win.py`** owns outbound TCP connection/reconnection, session lifecycle, H4 validation, HCI event logging, and ACL credit pacing.
- **`driver/Driver.c`** owns KMDF queues, child-device enumeration, packet copying, and cancellation/purge behavior.
- **`driver/install_driver.ps1`** removes prior root-enumerated project devices and packages before staging a replacement.
