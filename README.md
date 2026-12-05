# bluetoothOverWifi / VirtualBth

Stream raw Bluetooth HCI packets over TCP/Wi-Fi from a rooted Android phone to a **Windows** or **Linux** machine as a native local Bluetooth adapter — **no ADB, no USB passthrough, and no physical Bluetooth dongle required**.

- **Windows 10/11 (x64) support:** Uses a custom KMDF Bluetooth HCI transport driver (`VirtualBth.sys`) and an outbound Python client (`pc/bridge_win.py -c <PHONE_IP>`) with zero open listening ports on Windows and automatic reconnection.
- **Linux support:** Uses the kernel's built-in `hci_vhci` module (`/dev/vhci`) to expose a native `hci0` adapter managed by BlueZ (`bluetoothd`) — works on bare-metal, VMs, and Docker hosts.
- **Modular Android bridge:** A single `bt_bridge` daemon on the rooted phone loads device-specific backend plugins (`backend_*.c` or precompiled `.so`) at runtime and serves raw H4 frames over TCP port `9000`.

> **If anything fails during setup, jump straight to [Troubleshooting and Common Errors](#troubleshooting-and-common-errors).**

---

## Table of Contents

1. [Security Warning](#security-warning)
2. [Android Phone Bridge Setup](#1-android-phone-bridge-setup-root-required)
3. [Windows Host Setup](#2-windows-host-setup)
4. [Linux Host Setup (Bare-Metal, VM, or Docker)](#3-linux-host-setup-bare-metal-vm-or-docker)
5. [Linux-to-Linux Adapter Forwarding](#4-linux-to-linux-adapter-forwarding)
6. [Adding Support for Other Phones](#adding-support-for-other-phones)
7. [Troubleshooting and Common Errors](#troubleshooting-and-common-errors)
8. [License](#license)

---

## Security Warning

The TCP stream on port `9000` is **raw HCI over unencrypted, unauthenticated TCP**. Anyone who can reach port `9000` on the phone can inject HCI commands into the radio.

- **Never** expose port `9000` to the public internet.
- Run over a mesh VPN (Tailscale, WireGuard, NetBird) or a trusted local LAN, and restrict access to port `9000` to your host machine.

---

## 1. Android Phone Bridge Setup (Root Required)

The phone must be rooted (`su`) because the backend plugin opens `/dev/hwbt`, `/dev/ttyHS*`, `/dev/smd*`, or `/vendor/lib*/libbt-vendor.so` directly.

### Available Backend Plugins (`android/`)

- `android/backend_huawei.c` — Huawei / HiSilicon `/dev/hwbt` controllers (verified on Huawei P9 Lite, 32-bit ARM).
- `android/backend_libbt_vendor.c` — Generic AOSP `libbt-vendor.so` HAL wrapper.
- `android/backend_chardev.c` — Direct H4 character devices (`/dev/stpbt`, `/dev/hci_smd`, `/dev/ttyBT0`).

### Step 1: Compile `bt_bridge`

Match the binary architecture to the phone's `libbt-vendor.so` (`32-bit` `armv7a` vs. `64-bit` `aarch64`).

**On-device in Termux:**

```bash
pkg install clang
clang -O2 -Wall -Wextra -rdynamic -pthread android/bt_bridge.c -ldl -o bt_bridge
```

*When `-f backend_*.c` is passed at runtime, `bt_bridge` invokes `clang` automatically and caches the compiled `.so` plugin.*

To cross-compile a `.so` ahead of time with the Android NDK instead:

```bash
armv7a-linux-androideabi21-clang -O2 -Wall -rdynamic -pthread \
  android/bt_bridge.c -ldl -o bt_bridge

armv7a-linux-androideabi21-clang -O2 -Wall -shared -fPIC \
  android/backend_huawei.c -ldl -o backend_huawei.so
```

### Step 2: Inspect Hardware (Optional)

```bash
su -c './bt_bridge --device-info'
```

### Step 3: Stop Android's Bluetooth Stack and Start `bt_bridge`

```bash
su -c "svc bluetooth disable; service call bluetooth_manager 8; killall -9 com.android.bluetooth 2>/dev/null; ./bt_bridge -f backend_huawei.c"
```

*Pass `-f backend_huawei.so` if using a precompiled shared library.*

## 2. Windows Host Setup

Windows uses the `VirtualBth.sys` KMDF driver and runs `pc/bridge_win.py` as an **outbound client** (`-c <PHONE_IP>`), requiring no inbound firewall rules.

### Step 1: Enable Windows Test-Signing (Required Once)

Open **PowerShell as Administrator** and run:

```powershell
bcdedit /set testsigning on
```

Reboot Windows for the setting to take effect.

If Secure Boot blocks this, see [Windows: `bcdedit` blocked by Secure Boot](https://www.google.com/search?q=%23windows-bcdedit-blocked-by-secure-boot).

### Step 2: Install the Driver

Either download `VirtualBth-win64-v0.1.0-alpha.zip` from **Releases** (unchanged for `v0.2.0-alpha`) and extract it, or build from source using the Windows Driver Kit (WDK):

```powershell
.\driver\build_driver.ps1
.\driver\install_driver.ps1
```

### Step 3: Connect to the Phone

Run from **PowerShell as Administrator** (or let `start_bridge.ps1` self-elevate):

```powershell
.\pc\start_bridge.ps1 -PhoneAddress <PHONE_IP>
```

Or invoke Python directly:

```powershell
python .\pc\bridge_win.py -c <PHONE_IP>
```

The **VirtualBth** Bluetooth adapter appears in Device Manager and Windows Settings as soon as it connects, and automatically reconnects if `bt_bridge` on the phone restarts.

## 3. Linux Host Setup (Bare-Metal, VM, or Docker)

Linux does **not** require driver signing. It uses the kernel's built-in virtual HCI driver (`/dev/vhci`) so BlueZ (`bluetoothd`) treats the remote radio as a local `hci0` controller.

### Step 1: Load `hci_vhci` and Start BlueZ

```bash
sudo modprobe hci_vhci
sudo systemctl enable --now bluetooth
```

If `modprobe hci_vhci` fails or `/dev/vhci` is missing, see [Linux: `/dev/vhci` not found](https://www.google.com/search?q=%23linux-devvhci-not-found).

### Step 2: Compile and Run the Linux Virtual HCI Bridge

```bash
gcc -O2 -Wall -pthread linux/linux_bt_client.c -o linux/linux_bt_client

sudo ./linux/linux_bt_client 9000
```

Verify the virtual adapter appears:

```bash
hciconfig -a
bluetoothctl show
```

### Using the Virtual Adapter Inside Docker

Because `linux_bt_client` creates a real host-level `hci0` interface via `/dev/vhci`, containers can use Bluetooth without USB passthrough.

**Option A: D-Bus / BlueZ Access (Recommended)**

Mount the host D-Bus socket so the container talks to the host's `bluetoothd`:

```bash
docker run --rm -it \
  -v /var/run/dbus:/var/run/dbus \
  your-image
```

**Option B: Direct Raw HCI Access**

```bash
--net=host --cap-add=NET_ADMIN --cap-add=NET_RAW
```

Stop host `bluetoothd` if the container manages `hci0` exclusively via `HCI_CHANNEL_RAW` / `HCI_CHANNEL_USER`.

## 4. Linux-to-Linux Adapter Forwarding

You can also forward a physical `hciX` adapter from one Linux machine to another over TCP.

### Compile

```bash
gcc -O2 -Wall -pthread linux/linux_bt_server.c -o linux/linux_bt_server
gcc -O2 -Wall -pthread linux/linux_bt_uart.c -o linux/linux_bt_uart
```

### Machine A (Physical Adapter)

```bash
sudo ./linux/linux_bt_server 0 <MACHINE_B_IP> 9000
```

### Machine B (Virtual Adapter)

```bash
sudo ./linux/linux_bt_client 9000
```

Sample systemd units for auto-restarting the Linux bridges on disconnect are included in `linux/systemd/`.

## Adding Support for Other Phones

Every Android SoC vendor (Broadcom, HiSilicon, Qualcomm, MediaTek, Exynos) uses slightly different `libbt-vendor.so` opcodes or `/dev/*` device nodes.

- **If you want to port your phone yourself:** Follow `CONTRIBUTING.md` and submit a Pull Request with a new `android/backend_<device>.c` plugin implementing `android/bt_backend.h`.
- **If you need help adding your phone:** Open a GitHub Issue with the output of `su -c './bt_bridge --device-info'` along with your exact phone model, SoC, and Android version.

## Troubleshooting and Common Errors

### Linux: `/dev/vhci` Not Found

**Cause:** `hci_vhci` is not loaded, or you are inside a minimal container/VPS kernel built without `CONFIG_BT_HCIVHCI`.

**Fix:**

```bash
sudo modprobe hci_vhci
ls -l /dev/vhci
```

If `modprobe` says `Module hci_vhci not found`, install your distro's kernel extras package (e.g., `sudo apt install linux-modules-extra-$(uname -r)` on Ubuntu/Debian) or switch from an LXC container to a KVM VM / bare-metal kernel.

### Linux: `Device or Resource Busy` (`EBUSY`) When Starting `linux_bt_server`

**Cause:** `bluetoothd` still holds the physical `hciX` adapter.

**Fix:** `linux_bt_server` uses `HCI_CHANNEL_USER`, which requires the interface to be down first:

```bash
sudo hciconfig hci0 down
sudo ./linux/linux_bt_server 0 <TARGET_IP> 9000
```

### Android: `dlopen failed` or `wrong ELF class`

**Cause:** 32-bit vs. 64-bit mismatch between `bt_bridge` / `.so` plugin and `libbt-vendor.so`, or missing `/vendor/lib` in `LD_LIBRARY_PATH`.

**Fix:** Run `./bt_bridge --device-info` or `file /vendor/lib*/libbt-vendor.so` on the phone:

- If `32-bit`, compile with `armv7a-linux-androideabi21-clang` and run with `LD_LIBRARY_PATH=/vendor/lib:/system/lib`.
- If `64-bit`, compile with `aarch64-linux-android21-clang` and run with `LD_LIBRARY_PATH=/vendor/lib64:/system/lib64`.

### Android: Firmware Config Timeout or UART/SMD Open Failure

**Cause:** Android's native `com.android.bluetooth` service is still running and locking `/dev/hwbt`, `/dev/ttyHS*`, or `/dev/smd*`.

**Fix:** Disable Bluetooth and kill the service before launching `bt_bridge`:

```bash
su -c "svc bluetooth disable; service call bluetooth_manager 8; killall -9 com.android.bluetooth"
```

### Windows: `bcdedit` Blocked by Secure Boot

**Cause:** UEFI Secure Boot refuses `bcdedit /set testsigning on` (`The value is protected by Secure Boot policy`).

**Fix:** Reboot into UEFI/BIOS settings, temporarily disable **Secure Boot**, boot Windows, run `bcdedit /set testsigning on` as Administrator, and reboot once more.

### Windows: `CreateFileW` Fails or `VirtualBth` Radio Never Appears

**Cause:** Driver is not installed, `testsigning` is off, or `bridge_win.py` was not run as Administrator.

**Fix:**

1. Run `bcdedit` in an Admin terminal and confirm `testsigning Yes` is listed.
2. Re-run `.\driver\install_driver.ps1` as Administrator.
3. Check **Device Manager → System devices** for `VirtualBth`. The **Bluetooth** child device only enumerates *after* `bridge_win.py -c <PHONE_IP>` connects to the phone.

### Windows Cannot Connect to Phone (`Connection refused` / Timeout)

**Cause:** `bt_bridge` is not running on the phone, wrong phone IP, or Wi-Fi AP client isolation.

**Fix:**

- Confirm `bt_bridge` is listening on the phone: `ss -tulpn | grep 9000` (or `netstat -tlpn | grep 9000`).
- If on public/campus/hotel Wi-Fi with client isolation, connect both devices to **Tailscale**, **WireGuard**, or **NetBird** and pass the phone's VPN IP to `-c`.

### Bluetooth Connects, Discovery Works, but Audio Calls (HFP/SCO) Have No Sound

**Expected limitation:** This bridge currently forwards **HCI Commands (`0x01`), ACL Data (`0x02`), and Events (`0x04`)** (BLE, HID mice/keyboards, file transfers, serial/RFCOMM, gamepads).

Synchronous audio (`SCO` / `0x03`) is not implemented yet.

## License

Licensed under the **GNU General Public License v3.0** — see [`LICENSE`](https://www.google.com/search?q=LICENSE).
