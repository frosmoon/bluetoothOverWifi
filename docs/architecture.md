# Architecture and component map

## Maintained Windows to Android flow

1. `android/huawei_bt_bridge.c` (Broadcom/HiSilicon UART) or `android/j5_bt_bridge.c` (Qualcomm SMD) loads the device's Bluetooth vendor library, powers the controller, opens its transport, and runs firmware configuration.
2. The phone bridge connects as a TCP client to the host listener on port 9000. HCI events and ACL packets travel to the host; host HCI commands and ACL packets travel back to the phone controller.
3. `pc/bridge_win.py` translates raw H4 packets to and from the KMDF driver's private control-device IOCTL format. It creates a session per TCP connection and enables the virtual radio after the forwarding workers start.
4. `driver/Driver.c` exposes a control device (`\\.\VirtualBthBridge`) to the Python bridge and enumerates a Bluetooth child PDO (`MS_BTHX_BTHMINI`) for Windows' `BthPort` stack.

The socket is unauthenticated and unencrypted and assumes a trusted network (LAN or VPN). Bluetooth audio/SCO forwarding is not implemented.

## Other files

- `linux/linux_bt_client.c` creates a local virtual HCI adapter (`hci0`) via `/dev/vhci` and speaks the same raw H4-over-TCP framing as the Windows bridge.
- `linux/linux_bt_server.c` binds an existing physical `hciX` adapter via `HCI_CHANNEL_USER` and forwards raw H4 frames over TCP to `linux/linux_bt_client.c` or `linux/linux_bt_uart.c` (PTY + `N_HCI` UART line discipline).
- The Linux server/client parsers support H4 command, ACL, SCO, and ISO packet types.
- `driver/VirtualBth.vcxproj` is the Visual Studio KMDF project; `driver/build_driver.ps1` provides a standalone `cl`/`link`/`inf2cat`/`signtool` packaging flow.

## Important ownership boundaries

- The phone vendor library owns UART/SMD initialization and initial controller firmware patch loading. The bridge transports HCI packets afterward.
- `pc/bridge_win.py` owns TCP session lifecycle, H4 parsing, HCI event logging, and ACL credit pacing.
- `driver/Driver.c` owns KMDF queues, child-device enumeration, packet copying, and cancellation/purge behavior.
- `driver/install_driver.ps1` removes prior root-enumerated project devices and packages before staging a replacement.
