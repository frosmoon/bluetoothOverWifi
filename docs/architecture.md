# Architecture and component map

## Maintained Windows to Huawei flow

1. `huawei_bt_bridge.c` loads a Huawei Bluetooth vendor library, powers the controller, opens its UART, and asks the vendor library to configure firmware.
2. The phone bridge connects as a TCP client to the Windows listener on port 9000. UART H4 events and ACL packets travel to Windows; Windows HCI commands and ACL packets travel back to the UART.
3. `bridge_win.py` translates H4 packets to and from the KMDF driver's private control-device IOCTL format. It creates a session per TCP connection and enables the virtual radio after the forwarding workers start.
4. `Driver.c` exposes a control device to the Python bridge and a Bluetooth child device through the Windows Bluetooth HCI transport interface. The driver queues requests while the control bridge forwards packets.

The socket is unauthenticated and unencrypted. The current setup assumes a trusted network and a compatible 32-bit Huawei vendor library. It does not implement Bluetooth audio/SCO forwarding.

## Other files

- `pc.py` and `driver_wifi_pipe.py` are an older serial-port design with a two-byte network-order length prefix around each H4 frame. They do not use the raw H4-over-TCP framing in the maintained path.
- `j5_bt_bridge.c` is a distinct Android SMD transport implementation for a different controller/platform.
- `linux_bt_server.c` and `linux_bt_client.c` use Linux HCI user-channel sockets. `linux_bt_uart.c` attaches an HCI line discipline to a serial device and relays data to a TCP peer.
- The Linux server/client parsers support H4 command, ACL, SCO, and ISO packet types. The UART bridge relays raw H4 bytes and can bind to a selected IPv4 address.
- `VirtualBth.vcxproj` is the Visual Studio KMDF project; `build_driver.ps1` provides a separate direct compiler/linker packaging flow.
- `android.java` is a zero-byte placeholder.

## Important ownership boundaries

- The phone vendor library owns UART setup and initial controller firmware configuration. The bridge then transports HCI packets.
- `bridge_win.py` owns TCP session lifecycle, H4 parsing, HCI event logging, and ACL credit pacing.
- `Driver.c` owns KMDF queues, child-device enumeration, packet copying, and cancellation/purge behavior.
- `install_driver.ps1` removes prior root-enumerated project devices and packages before staging a replacement. Review that cleanup carefully before changing installation behavior.
