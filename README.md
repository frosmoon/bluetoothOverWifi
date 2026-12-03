# Bluetooth over Wi-Fi

This is an experimental Bluetooth HCI bridge. A rooted Android phone supplies the Bluetooth controller; Windows loads a KMDF bus driver and talks to the phone over TCP. The Windows radio child is created after the phone connects to the bridge.

The maintained path in this repository is `Driver.c` + `bridge_win.py` on Windows and `huawei_bt_bridge.c` on the rooted Huawei phone. Other files are experiments or earlier protocols; they are not interchangeable with this path. See [docs/architecture.md](docs/architecture.md), [docs/protocol.md](docs/protocol.md), and [docs/troubleshooting.md](docs/troubleshooting.md).

## Windows

1. Install the Windows Driver Kit and Visual Studio C++ build tools.
2. In an Administrator PowerShell opened in this project, build and sign the driver package:

   ```powershell
   .\build_driver.ps1
   ```

   The build creates a local test-signing certificate and trusts it only when run elevated. Windows test-signing mode may also need to be enabled, and Secure Boot policy can prevent enabling it. This is development-only; check Windows driver-signing requirements for the target machine.

3. Install or replace the driver from the generated package:

   ```powershell
   cd .\pkg
   .\install_driver.ps1
   cd ..
   ```

   Windows may request a restart after installing the test-signed driver. Restart before continuing if it does.
4. Start the PC bridge:

   ```powershell
   .\start_bridge.ps1
   ```

   It prints the PC address to use from the phone and listens on TCP port 9000. If Windows has multiple active IPv4 addresses, choose the one reachable from the phone and pass it with `-PhoneAddress 192.168.1.20`.

## Rooted Android phone

The Huawei vendor library on this setup is 32-bit, so the bridge must also be built as 32-bit ARM. Termux's default `clang` targets the phone's 64-bit ABI. Install the Termux multilib sysroot, then explicitly target 32-bit ARM:

```sh
pkg install clang ndk-multilib file
clang --target=armv7a-linux-androideabi24 -O2 -fPIE -pie -Wall huawei_bt_bridge.c -ldl -o huawei_bt_bridge
file ./huawei_bt_bridge
```

With the Windows bridge running, restart Android Bluetooth and start the daemon as root, using the PC IP shown by `start_bridge.ps1`:

```sh
su -c "service call bluetooth_manager 8; killall -9 com.android.bluetooth 2>/dev/null; sleep 1; LD_LIBRARY_PATH=/vendor/lib:/vendor/lib/hw:/system/lib:/system/lib/hw ./huawei_bt_bridge PC_IP 9000"
```

The phone bridge opens the Huawei vendor Bluetooth library/UART, loads controller firmware, then connects to Windows. Once connected, Windows should enumerate the virtual radio and begin HCI initialization. Pairing and discovery only work after that initialization succeeds.

## Linux bridge experiments

`linux_bt_server.c` is a TCP client that takes over a local HCI adapter through `HCI_CHANNEL_USER`; `linux_bt_uart.c` listens for that TCP connection and attaches a UART HCI line discipline to a PTY. These tools are experimental and separate from the maintained Windows/Huawei path. They now parse HCI ISO frames, but have not been stress-tested with LE Audio.

Build them on the Linux hosts with the system C compiler, then install the binaries at `/usr/local/sbin/linux_bt_server` and `/usr/local/sbin/linux_bt_uart`. Example systemd units and environment files are in [`systemd/`](systemd/). Copy the service files into `/etc/systemd/system/`, copy the corresponding `.env.example` files to `/etc/default/linux-bt-uart` and `/etc/default/linux-bt-server`, edit the IP addresses and adapter index, then run `systemctl daemon-reload` and enable/start the services.

Set `BIND_IP` to the listener host's Tailscale IPv4 address to avoid listening on every interface. The TCP protocol itself still has no authentication or encryption; use Tailscale ACLs to restrict which peer can connect. Do not expose port 9000 to untrusted Wi-Fi or the public Internet.

## Known limits

- This is experimental and currently targeted at a rooted Huawei phone with the expected HiSilicon vendor library and UART.
- The driver has not been built or run on Windows in this development environment. The actual Windows WDK build and Device Manager status are required to validate it.
- `pc.py` and `driver_wifi_pipe.py` are an older serial-port bridge using a different length-prefixed protocol; they are not used by this setup.
- `j5_bt_bridge.c`, `linux_bt_server.c`, `linux_bt_client.c`, and `linux_bt_uart.c` are separate Linux/J5/UART experiments. Their protocol and setup differ from the maintained Windows/Huawei path.
- `android.java` is empty and has no implementation.
- There is no automated test suite or CI configuration in the repository. The Windows kernel driver and phone vendor-library integration require their target environments for runtime validation.

## Repository map

| File | Purpose |
| --- | --- |
| `Driver.c`, `VirtualBth.inf`, `VirtualBth.vcxproj` | KMDF bus driver, package metadata, and Visual Studio project |
| `build_driver.ps1`, `install_driver.ps1` | Build/sign and install the Windows driver package |
| `bridge_win.py`, `start_bridge.ps1` | Windows TCP/HCI bridge and startup helper |
| `huawei_bt_bridge.c` | Rooted Android/Termux bridge for a Huawei vendor Bluetooth library and UART |
| `pc.py`, `driver_wifi_pipe.py` | Older Windows virtual-COM/length-prefixed TCP implementation |
| `j5_bt_bridge.c` | Separate J5 Android SMD transport experiment |
| `linux_bt_server.c`, `linux_bt_client.c`, `linux_bt_uart.c` | Linux HCI-user-channel and UART transport experiments |

## Security and operational notes

- The TCP listener binds to `0.0.0.0:9000`; use a trusted network. This protocol has no authentication or encryption.
- The startup script creates an inbound Windows Firewall allow rule for TCP 9000. Remove that rule when you no longer need the bridge.
- The driver package uses a locally generated test certificate. Test-signing and trusting that certificate are development steps, not production deployment guidance.
- The bridge depends on undocumented/device-specific vendor ABI behavior and direct access to Bluetooth HCI. A malformed or unsupported packet can disconnect the session; driver defects could affect system stability.
