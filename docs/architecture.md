# Architecture and Component Map

## Maintained Windows-to-Android Flow

1. `android/bt_bridge.c` dynamically loads a device backend plugin (`android/backend_huawei.c`, `android/backend_libbt_vendor.c`, `android/backend_chardev.c`, `android/backend_j5.c`, or `android/backend_qcom_smd.c`) via `bt_backend_entry()` and initializes the controller. It can listen or connect over TCP; listener mode accepts an optional `BTMAC` address preface before H4. Connect mode is v1 passthrough because v1 has no symmetric identity negotiation.

2. `pc/bridge_win.py -c <PHONE_IP>` connects outbound as a TCP client to the phone on port `9000` (automatically reconnecting when the phone daemon restarts) and translates raw H4 packets to and from the KMDF driver's private control-device IOCTL format. It creates a session per TCP connection and enables the virtual radio before parking reads.

3. `driver/Driver.c` exposes a control device (`\\.\VirtualBthBridge`) to the Python bridge and enumerates a Bluetooth child PDO (`MS_BTHX_BTHMINI`) for Windows' `BthPort` stack.

The socket is unauthenticated and unencrypted and assumes a trusted network (LAN or mesh VPN). Windows exposes zero inbound listening ports in `-c` client mode. Bluetooth audio/SCO forwarding is not implemented.

## Other Files

- `linux/linux_bt_client.c` creates a local virtual HCI adapter (`hci0`) via `/dev/vhci`; it can listen for a Linux physical-adapter forwarder or connect out to an Android listener. Connect mode can request an address with the optional `BTMAC` preface; passthrough sends plain H4.
- `linux/linux_bt_server.c` binds an existing physical `hciX` adapter via `HCI_CHANNEL_USER` and forwards raw H4 frames over TCP. It can connect to a peer or listen for one; listener mode consumes an optional `BTMAC` preface but cannot reprogram the physical adapter address.
- `linux/linux_bt_uart.c` attaches a PTY to the Linux H4 UART line discipline and can listen or connect to its TCP peer.
- The Linux server/client parsers support H4 command, ACL, SCO, and ISO packet types.
- `driver/VirtualBth.vcxproj` is the Visual Studio KMDF project.
- `driver/build_driver.ps1` provides a standalone `cl`/`link`/`inf2cat`/`signtool` packaging flow.

## Important Ownership Boundaries

- **`android/backend_*.c`** owns vendor library initialization, firmware patch loading, and reading/writing H4 frames to the hardware transport.
- **`android/bt_bridge.c`** owns plugin loading/compilation, TCP listener lifecycle, and H4 stream reassembly.
- **`pc/bridge_win.py`** owns outbound TCP connection/reconnection, session lifecycle, H4 validation, HCI event logging, and ACL credit pacing.
- **`driver/Driver.c`** owns KMDF queues, child-device enumeration, packet copying, and cancellation/purge behavior.
- **`driver/install_driver.ps1`** removes prior root-enumerated project devices and packages before staging a replacement.
