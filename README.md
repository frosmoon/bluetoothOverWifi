# bluetoothOverWifi / VirtualBth

This repository forwards Bluetooth HCI traffic over TCP. It has two kinds of
endpoints:

- **Host adapters** expose a remote controller to an operating system. Windows
  uses the VirtualBth KMDF driver; Linux uses the kernel `hci_vhci` interface.
- **Controller bridges** connect to a physical Bluetooth controller. The
  Android daemon uses a device backend; the Linux HCI server uses a physical
  `hciX` adapter.

The current network protocol is v1: an optional one-sided address preface
followed by H4. It does not negotiate capabilities, authenticate peers, or
confirm an identity change. A symmetric, versioned negotiation protocol
(`BTHP` `HELLO`/`HELLO_ACK`) is specified in [`docs/protocol.md`](docs/protocol.md),
but is not implemented across the platforms yet. This checkout is therefore not
yet the completed all-pairs interoperability target.

## What works today

| Host side | Controller side | Connection setup | Status |
|---|---|---|---|
| Windows VirtualBth | Android `bt_bridge` | Either can listen; standard verified flow has Windows connect to Android | Windows-to-Android is hardware-verified with Huawei P9 Lite / HiSilicon Hi1102; reverse v1 direction is unverified and uses the controller's current address |
| Linux `/dev/vhci` | Android `bt_bridge` | Either side can listen; Android `-c` connects to Linux `--listen` | H4 connection modes are implemented in v1; unverified on target hardware. Reverse direction does not negotiate a requested address |
| Windows VirtualBth | Linux physical `hciX` | Either Windows listens and Linux connects, or Linux listens and Windows connects | Both TCP directions are implemented; Linux keeps its physical address; pairing is not runtime-verified |
| Linux `/dev/vhci` | Linux physical `hciX` | `linux_bt_server` connects to the `linux_bt_client` listener | Implemented; this exact pairing is not separately identified in the audit as verified |
| Linux UART HCI | Linux physical `hciX` | `linux_bt_server` connects to the `linux_bt_uart` listener | Recorded as runtime-verified in the audit |
| Android `bt_bridge` | Android host endpoint | — | Not supported; this checkout has no Android host-adapter endpoint |
| Windows VirtualBth | Windows controller endpoint | — | Not supported; this checkout has no Windows controller endpoint |

Windows VirtualBth and Linux `/dev/vhci` are both **host adapters**. They are
not controller bridges and are not a useful direct pairing with each other.
The bridge on the other end must provide a physical controller.

## Protocol and Bluetooth address

TCP carries concatenated H4 frames without a length prefix. Commands, ACL data,
and events are used by the Windows path. The Linux HCI tools also parse SCO and
ISO frames, but that does not mean every backend or host adapter supports
audio or ISO traffic.

There are two distinct address concepts: **reported identity** is the BD_ADDR
returned to the host, and **controller identity** is the address used by the
radio over the air. They must agree. Rewriting only `HCI_Read_BD_ADDR` is not a
valid virtual-address implementation. The optional 12-byte `BTMAC\x01`
preface requests that a controller bridge program the requested BD_ADDR. It is
followed by six address bytes in display order. Android accepts this preface or
a plain H4 stream. Plain H4 uses the controller's current address. The
`qcom-smd` backend attempts controller-specific programming; if programming
fails, it no longer spoofs the reported address and the requested session is
rejected. Other backends must prove they can program the on-air identity before
they can claim virtual-address support. See
[`docs/protocol.md`](docs/protocol.md).

### Linux virtual adapter address modes

`linux_bt_client` defaults to **passthrough**: it sends no address request, so
the controller side uses its current address. To request a separately assigned
unicast address from a compatible peer, connect with `--mac`:

```bash
sudo ./linux/linux_bt_client --connect 192.0.2.10 --port 9000 \
  --mac virtual:02:11:22:33:44:55

````

Use `--mac passthrough` to explicitly select the default. `virtual:` requires an assigned unicast address. This v1 request has no capability negotiation or identity-result response. It only succeeds with a peer and controller backend that can program the actual on-air address. It is not applied by a Linux HCI user channel forwarding a physical adapter. BR/EDR public BD_ADDR programming is controller-specific; LE random addresses use separate HCI procedures.

Windows `bridge_win.py` has a similar configurable address (`--mac`, default generated and saved in `pc/bt_mac.conf`; `--mac none` requests passthrough). The address is a Bluetooth device address, not a Wi-Fi or Ethernet MAC.

## Security

TCP port 9000 is currently unauthenticated and unencrypted. Anyone who can reach a listening bridge can send HCI commands to its radio or sniff pairing traffic. Until Protocol v2 transport authentication is implemented, bind listeners to a trusted LAN or mesh VPN interface (WireGuard/Tailscale/NetBird) and restrict port 9000 at the firewall. The `BTMAC` preface is not authentication or encryption.

## Roadmap (Protocol v2 & Authentication)

Planned work tracked in `AGENTS.md` and [`docs/protocol.md`](https://www.google.com/search?q=docs/protocol.md):

1. **Protocol v2 framing (`BTHP` `HELLO`/`HELLO_ACK`):** Versioned binary framing with explicit endpoint role (`HOST` vs. `CONTROLLER`), H4 packet type and MTU capability negotiation, truthful `BD_ADDR` status reporting, and deliberate v1 compatibility where permitted.
2. **Mutual Authentication & Encrypted Transport:** Pre-shared key + ephemeral key exchange (`X25519` + PSK) before capability/MAC negotiation or radio activation, followed by AEAD-encrypted frames (`ChaCha20-Poly1305` or `AES-256-GCM`) with monotonic counters to prevent sniffing, replay, and unauthorized HCI injection.
3. **Cross-platform endpoint coverage:**
   - Windows controller provider via WinUSB/`libusb` (required because Windows' native `BthPort.sys` exclusively locks built-in/paired adapters).
   - Android host adapter gated on kernel `CONFIG_BT_HCIVHCI` or a custom HAL shim (stock Android does not expose `/dev/vhci`).
4. **Automated verification:** Framing, handshake, auth failure, identity rejection, reconnect session isolation, and bidirectional TCP tests.

## Android controller bridge (root required)

`android/bt_bridge.c` loads one plugin using `bt_backend_entry()` from `android/bt_backend.h`, opens its controller transport, and can listen on TCP port 9000 or connect out to a listener with `-c <PEER_IPV4>`. Listener mode accepts the optional `BTMAC` preface; connect mode currently uses the controller's existing address because v1 has no symmetric address negotiation.

Backends in this checkout:

- `backend_huawei.c` — Huawei / HiSilicon device nodes; documented hardware verification is Huawei P9 Lite, 32-bit ARM.
- `backend_libbt_vendor.c` — generic AOSP `libbt-vendor.so` wrapper; additional SoCs are marked unverified.
- `backend_chardev.c` — tries common raw H4 character-device paths.
- `backend_j5.c` — Samsung J5 / Qualcomm SMD-oriented vendor and raw-channel implementation.
- `backend_qcom_smd.c` — Qualcomm WCNSS SMD backend with optional address programming. Its source describes J5 and J2 Core testing; the audit does not list that as verified runtime evidence.

Build `bt_bridge` on the phone with an architecture matching the vendor libraries, or cross-compile with the Android NDK:


```bash
clang -O2 -Wall -Wextra -rdynamic -pthread \
  android/bt_bridge.c -ldl -o bt_bridge

```

The bridge compiles a `.c` plugin at startup with `clang` and caches the `.so` under `/data/local/tmp/bt_plugins`:


```bash
su -c './bt_bridge --device-info'
su -c 'svc bluetooth disable; service call bluetooth_manager 8; killall -9 com.android.bluetooth 2>/dev/null; ./bt_bridge -f android/backend_huawei.c'

```

To connect Android to a listening Linux VHCI host instead, add `-c`:


```bash
su -c './bt_bridge -f android/backend_huawei.c -c <LINUX_IP> -p 9000'

```

In this reverse v1 direction, the Linux host's configured virtual address is not sent to Android. Use the controller's existing identity until v2 address negotiation is implemented.

To use another plugin, pass its source or shared library to `-f`. The matching rooted phone, vendor library, device node, and radio are needed for runtime validation. Do not infer support for a phone solely from a generic backend compiling.

## Windows host adapter

Windows uses the KMDF driver `driver/Driver.c` and the Python bridge `pc/bridge_win.py`. The driver creates a root-enumerated VirtualBth bus device and a Bluetooth child PDO; Python connects to (or listens for) the controller bridge and translates between H4 and the driver's private IOCTL layout.

### Build and install

Build requires Windows, Visual Studio C/C++ tools, and the WDK:


```powershell
.\driver\build_driver.ps1
.\driver\pkg\install_driver.ps1

```powershell

The build creates a local test certificate. Enable test-signing in an Administrator PowerShell and reboot before installing the test-signed driver:


```powershell
bcdedit /set testsigning on

```powershell

Secure Boot policy may prevent this setting. The installer and runtime steps require Administrator privileges.

### Connect to Android


```powershell
python .\pc\bridge_win.py --connect <ANDROID_IP>

```powershell

The client sends the `BTMAC` preface and reconnects when the connection ends. Use `--mac <XX:XX:XX:XX:XX:XX>`, `--mac generate`, or `--mac none` to choose the requested Bluetooth address behavior.

### Connect a Linux physical controller to Windows

For this topology, run Windows in listening mode, then have the Linux physical-adapter forwarder connect to it:


```powershell
python .\pc\bridge_win.py --port 9000

```powershell


```bash
sudo ./linux/linux_bt_server <WINDOWS_IP> 9000 <HCI_INDEX>

```

This path uses plain H4; the Linux forwarder sends no `BTMAC` request. Stop BlueZ management of that physical adapter and bring it down before binding `HCI_CHANNEL_USER`.

The TCP direction can be reversed. Run the Linux physical-controller bridge as a listener, then connect Windows to it:


```bash
sudo hciconfig hci0 down
sudo ./linux/linux_bt_server --listen 9000 0.0.0.0 0

```


```powershell
python .\pc\bridge_win.py --connect <LINUX_IP>

```powershell

The Linux listener consumes the Windows `BTMAC` preface so the H4 stream can start, but a physical adapter retains its own address. Choose Windows `--mac none` when connecting to this topology if you do not want a requested address that the Linux physical controller cannot apply.

## Linux host adapter

`linux/linux_bt_client.c` creates a virtual HCI controller through `/dev/vhci` once and keeps it present while its TCP peer reconnects. It can listen for a Linux physical-adapter forwarder (the default), or connect out to an Android controller bridge:


```bash
make -C linux
sudo modprobe hci_vhci
sudo ./linux/linux_bt_client --listen 9000

```

For Android, use `--connect <ANDROID_IP> --port 9000`. Passthrough is the default; a virtual address can be requested with `--mac virtual:XX:XX:XX:XX:XX:XX`. After connection, check `hciconfig -a` or `bluetoothctl show` for the virtual adapter. This Linux-to-Android path has not been hardware-verified in the audit.

## Linux physical-controller forwarding

`linux/linux_bt_server.c` binds a physical `hciX` adapter through `HCI_CHANNEL_USER` and can connect to a TCP listener or listen for a peer. `linux/linux_bt_uart.c` can likewise listen or connect, then attaches the stream to a UART H4 line discipline through a PTY.

Linux-to-Linux physical-adapter to UART-HCI pair (the combination recorded as verified in the audit):


```bash
# Machine A: physical adapter connects to Machine B
sudo hciconfig hci0 down
sudo ./linux/linux_bt_server <MACHINE_B_IP> 9000 0

# Machine B: UART HCI listener; optional bind address can be a VPN address
sudo ./linux/linux_bt_uart 9000 <BIND_IP>

```

To use `/dev/vhci` on Machine B instead, run `sudo ./linux/linux_bt_client --listen 9000`. That pairing is implemented but is not separately identified as hardware-verified in the audit.

The Linux server and UART listener examples in `linux/systemd/` restart after disconnects. Bind listeners to a trusted VPN address where possible.

## Packet and feature limits

- Windows BTHX is configured for up to 4096 bytes per ACL transfer. The Python bridge paces ACL traffic using controller buffer credits.
- Windows-to-Android forwarding supports HCI commands, ACL data, and events. SCO audio is not implemented in this path, despite the driver's capability response needed for Windows stack startup.
- The Linux C parsers support H4 command, ACL, SCO, and ISO packet types. Actual radio, kernel, and peer support still applies.
- Android daemon and Linux listener TCP endpoints currently have no built-in access control. Restrict them at the VPN or firewall layer until Protocol v2 auth lands.

## Adding an Android backend

Implement the ABI in `android/bt_backend.h`; keep socket handling and H4 TCP framing in `bt_bridge.c`. See [`CONTRIBUTING.md`](CONTRIBUTING.md) for the plugin contract and porting checklist. Keep hardware claims in the README and [`docs/audit.md`](docs/audit.md) tied to actual verification.

## Troubleshooting

- **Android cannot open the controller:** stop Android Bluetooth first, check the target device node and vendor library, and match the bridge/plugin bitness to the phone.
- **Linux has no `/dev/vhci`:** load `hci_vhci`; the kernel must include `CONFIG_BT_HCIVHCI`.
- **Linux physical adapter reports busy:** bring the adapter down and stop other users before opening `HCI_CHANNEL_USER`.
- **Windows has no radio:** verify the test-signing state, driver installation, Administrator access, and Python bridge logs.
- **No audio on Windows:** SCO forwarding is not implemented in this path.

See [`docs/troubleshooting.md`](docs/troubleshooting.md) for more detail.

## License
GNU General Public License v3.0; see [LICENSE](LICENSE)
