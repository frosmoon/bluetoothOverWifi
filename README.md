# Bluetooth over Wi-Fi

Raw Bluetooth HCI-over-TCP bridge. A rooted Android phone (or secondary Linux box) exposes its physical Bluetooth radio over TCP, and a Linux or Windows host attaches it as a native local Bluetooth adapter.

All active bridges speak the same raw **HCI H4 over TCP** stream (default port `9000`):
- `0x01` HCI Command
- `0x02` HCI ACL Data
- `0x03` HCI SCO Data
- `0x04` HCI Event
- `0x05` HCI ISO Data

## Status

- **Linux host (`linux_bt_client.c` via `/dev/vhci`):** Fully working. Verified with BLE/BR-EDR scanning, SSP passkey pairing, bonding, SDP/GATT resolution, and OBEX file transfers. Ready for Home Assistant and headless Linux deployments.
- **Linux-to-Linux (`linux_bt_server.c` + `linux_bt_uart.c`):** Working (`HCI_CHANNEL_USER` over TCP + PTY/UART). Includes systemd units in `systemd/`.
- **Huawei Android bridge (`huawei_bt_bridge.c`):** Fully working (Broadcom/HiSilicon UART via `libbt-vendor-hisi.so`).
- **Samsung Galaxy J5 `SM-J510FN` bridge (`j5_bt_bridge.c`):** Fully working (Qualcomm `msm8916` WCN3620 via `/dev/smd2` and `/dev/smd3`).
- **Windows host (`Driver.c` + `bridge_win.py`):** Built for the same raw H4 TCP protocol, **pending live runtime verification** against the fixed phone bridges.

---

## Linux Host (`linux_bt_client.c`)

Creates a virtual kernel HCI device (`hci0`) via `/dev/vhci` so BlueZ, `bluetoothctl`, `obexd`, and Home Assistant treat the remote phone radio as a local adapter.

### Build & Run

```bash
sudo modprobe hci_vhci
gcc -O2 -Wall -Wextra -pthread linux_bt_client.c -o linux_bt_client
sudo ./linux_bt_client 9000
```

Once a phone connects, verify the controller in another terminal:

```bash
bluetoothctl show
```

### Home Assistant (Docker)

Once `hci0` is up on the host, pass D-Bus into the Home Assistant container so its Bluetooth integration can talk to host BlueZ:

```yaml
services:
  homeassistant:
    volumes:
      - /run/dbus:/run/dbus:ro
    cap_add:
      - NET_ADMIN
      - NET_RAW
```

### Headless OBEX File Transfers (Optional)

Desktop Linux distros run `obexd` automatically. On a headless server (Ubuntu Server), run `obexd` inside a user D-Bus session to receive files:

```bash
dbus-run-session /usr/libexec/bluetooth/obexd -n -a -p bluetooth,opp,filesystem -r ~/Downloads
```

### Linux-to-Linux Alternative (`linux_bt_server.c` + `linux_bt_uart.c`)

To forward an existing local `hciX` adapter from one Linux machine to another without `/dev/vhci`, install `linux_bt_server` and `linux_bt_uart` to `/usr/local/sbin/` and configure the unit files in `systemd/`.

---

## Rooted Android Phone Bridges

Stop Android's Bluetooth stack before launching a bridge so `com.android.bluetooth` does not fight over the UART or SMD channels.

### Huawei (Broadcom / HiSilicon UART)

Uses `libbt-vendor-hisi.so`, forces `BT_VND_OP_LPM_WAKE_SET_STATE` awake, and intercepts `HCI_Reset` (`0x0c03`) with a synthetic `Command Complete` so the Broadcom UART does not drop back to `115200` baud mid-session.

- **Compile (in Termux on the phone):**
  ```bash
  pkg install -y clang
  clang -O2 -Wall -Wextra -pthread huawei_bt_bridge.c -ldl -o huawei_bt_bridge
  ```
  *(If Termux defaults to 64-bit `aarch64` while `/vendor/lib/libbt-vendor-hisi.so` is 32-bit, install `ndk-multilib` and compile with `--target=armv7a-linux-androideabi24`.)*
- **Run:**
  ```bash
  su -c "svc bluetooth disable 2>/dev/null || service call bluetooth_manager 8; killall -9 huawei_bt_bridge com.android.bluetooth 2>/dev/null; sleep 1; ./huawei_bt_bridge <HOST_IP> 9000"
  ```
- **Restore normal Android Bluetooth:**
  ```bash
  su -c "svc bluetooth enable 2>/dev/null || service call bluetooth_manager 6"
  ```

### Samsung Galaxy J5 `SM-J510FN` (Qualcomm `msm8916` SMD)

Uses 32-bit `/system/lib/libbt-vendor.so` over Qualcomm Shared Memory Driver channels (`/dev/smd3` for HCI commands/events, `/dev/smd2` for ACL data), translating between packet-based SMD reads/writes and stream-framed H4 over TCP.

- **Compile (in Termux on the phone):**
  ```bash
  pkg install -y clang
  clang -O2 -Wall -Wextra -pthread j5_bt_bridge.c -ldl -o j5_bt_bridge
  ```
- **Run:**
  ```bash
  su -c "settings put global bluetooth_on 0 && service call bluetooth_manager 8 && killall -9 j5_bt_bridge com.android.bluetooth 2>/dev/null; sleep 1; ./j5_bt_bridge <HOST_IP> 9000"
  ```
- **Restore normal Android Bluetooth:**
  ```bash
  su -c "settings put global bluetooth_on 1 && service call bluetooth_manager 6"
  ```

---

## Adding / Porting a New Android Device

Every rooted Android phone uses one of four underlying HCI transports. Run `bt_probe.sh` on the target phone to inspect its SoC, ABI, vendor `.so` library, and kernel device nodes:

```bash
adb push bt_probe.sh /data/local/tmp/
adb shell "su -c 'sh /data/local/tmp/bt_probe.sh'"
```

*(Or run `su -c "sh bt_probe.sh"` directly inside Termux on the phone.)*

Match the probe output to the right template:

| Probe Findings | Transport Type | Base Template & Required Changes |
| --- | --- | --- |
| `/dev/ttyHS*` or `/dev/ttySAC*` + `.hcd` firmware path in `libbt-vendor*.so` | **Broadcom UART** | Copy `huawei_bt_bridge.c`. Update the `dlopen()` path to the `.so` found by `bt_probe.sh` and match the binary ABI (`32-bit` vs `64-bit`). Keep the `0x0c03` reset intercept and wake-assert logic. |
| `/dev/smd2` and `/dev/smd3` (`msm8916`, `msm8974`, etc.) | **Qualcomm SMD** | Copy `j5_bt_bridge.c`. Update `dlopen()` path and BD_ADDR file path if different (e.g. `/persist/bluetooth/.bt_nv.bin` or fallback MAC). |
| `/dev/ttyHS*` + `qca` / `ROME` / `Cherokee` strings in `libbt-vendor*.so` | **Qualcomm UART (QCA)** | Uses standard H4 framing over `/dev/ttyHS*` via `libbt-vendor.so` (`BT_VND_OP_POWER_CTRL` -> `USERIAL_OPEN` -> `FW_CFG`), without Broadcom's `0x0c03` baud-reset quirk. |
| `/dev/stpbt` (`mt67xx` / MediaTek) | **MediaTek STPBT** | No `libbt-vendor` UART dance needed—power on via `rfkill` / `wmt` and read/write raw H4 frames directly on `/dev/stpbt`. |

On Android 8+ devices using Treble HIDL (`android.hardware.bluetooth@1.0-service`), stop the vendor HAL service before opening the device node (`stop vendor.bluetooth-1-0` or `killall android.hardware.bluetooth@1.0-service`).

---

## Windows Host (`Driver.c` + `bridge_win.py`)

> **Note:** Not yet runtime-verified against the updated `huawei_bt_bridge` / `j5_bt_bridge`.

1. Install the Windows Driver Kit (WDK) and Visual Studio C++ Build Tools.
2. In an elevated PowerShell prompt in this directory, build and test-sign the KMDF driver:
   ```powershell
   .\build_driver.ps1
   ```
3. Install the driver package (reboot if prompted):
   ```powershell
   cd .\pkg
   .\install_driver.ps1
   cd ..
   ```
4. Start the Windows TCP-to-KMDF bridge on port `9000`:
   ```powershell
   .\start_bridge.ps1
   ```
   Pass `-PhoneAddress <IP>` if Windows has multiple active network interfaces.

---

## Repository Map

| File | Purpose |
| --- | --- |
| `linux_bt_client.c` | Production Linux `/dev/vhci` virtual adapter (receives H4 over TCP from Android bridges) |
| `linux_bt_server.c`, `linux_bt_uart.c` | Linux-to-Linux `HCI_CHANNEL_USER` and PTY/UART TCP forwarders |
| `systemd/` | Systemd unit and environment templates for `linux_bt_server` / `linux_bt_uart` |
| `huawei_bt_bridge.c` | Rooted Android bridge for Huawei Broadcom/HiSilicon UART |
| `j5_bt_bridge.c` | Rooted Android bridge for Samsung Galaxy J5 (`msm8916`) Qualcomm SMD |
| `bt_probe.sh` | Rooted Android hardware/HAL inspection script for porting new devices |
| `Driver.c`, `VirtualBth.inf`, `VirtualBth.vcxproj` | Windows KMDF virtual Bluetooth bus driver |
| `build_driver.ps1`, `install_driver.ps1` | Windows WDK build, test-signing, and driver installation scripts |
| `bridge_win.py`, `start_bridge.ps1` | Windows TCP-to-driver user-space bridge and startup helper |
| `pc.py`, `driver_wifi_pipe.py` | Legacy length-prefixed serial/COM prototype (unused by current H4 bridges) |

## Security

The TCP stream carries raw unencrypted HCI traffic with no authentication. Run it only over a trusted LAN or a VPN (such as Tailscale with ACLs), and do not expose port `9000` to untrusted networks.
