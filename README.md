# bluetoothOverWifi / VirtualBth

Stream raw Bluetooth HCI packets over TCP/Wi-Fi from a rooted Android phone to a **Linux** or **Windows** machine as a native local Bluetooth adapter — **no ADB, no USB passthrough, and no physical Bluetooth dongle required**.

- **Linux support:** No kernel driver signing or out-of-tree modules needed. If your Linux server, VM, or Docker host has no Bluetooth hardware, loading the standard `hci_vhci` module gives you a real `hci0` adapter managed by BlueZ.
- **Windows 10/11 (x64) support:** Uses a custom KMDF Bluetooth HCI transport driver (`VirtualBth.sys`) and a Python bridge (`pc/bridge_win.py`). Requires Windows test-signing mode until signed with an EV certificate.
- **No ADB dependency:** A small C binary runs directly on the rooted phone, initializes the controller via `libbt-vendor.so`, and streams raw H4 frames over TCP port `9000`.

> **If anything fails during setup, jump straight to [Troubleshooting and Common Errors](#troubleshooting-and-common-errors).**

---

## Table of Contents

1. [Security Warning](#security-warning)
2. [Linux Host Setup](#1-linux-host-setup-bare-metal-vm-or-docker)
3. [Windows Host Setup](#2-windows-host-setup)
4. [Android Phone Bridge Setup](#3-android-phone-bridge-setup-root-required)
5. [Linux-to-Linux Adapter Forwarding](#4-linux-to-linux-adapter-forwarding)
6. [Adding Support for Other Phones](#adding-support-for-other-phones)
7. [Troubleshooting and Common Errors](#troubleshooting-and-common-errors)
8. [License](#license)

---

## Security Warning

The TCP stream on port `9000` is **raw HCI over unencrypted, unauthenticated TCP**. Anyone who can reach port `9000` can inject HCI commands into the radio.

- **Never** expose port `9000` to the public internet.
- Run over a trusted local LAN or a mesh VPN (Tailscale, WireGuard, NetBird).

---

## 1. Linux Host Setup (Bare-Metal, VM, or Docker)

Linux does **not** require driver signing. It uses the kernel's built-in virtual HCI driver (`/dev/vhci`) so BlueZ (`bluetoothd`) treats the remote phone's radio as a local `hci0` controller.

### Step 1: Load `hci_vhci` and start BlueZ

```bash
sudo modprobe hci_vhci
sudo systemctl enable --now bluetooth
```

If `modprobe hci_vhci` fails or `/dev/vhci` is missing, see [Linux: `/dev/vhci` not found](#linux-devvhci-not-found).

### Step 2: Compile and run the Linux host listener

```bash
gcc -O2 -Wall -pthread linux/linux_bt_client.c -o linux/linux_bt_client

sudo ./linux/linux_bt_client 9000
```

Once the phone connects (see [Section 3](#3-android-phone-bridge-setup-root-required)), verify the virtual adapter appears:

```bash
hciconfig -a
bluetoothctl show
```

### Using the virtual adapter inside Docker

Because `linux_bt_client` creates a real host-level `hci0` interface via `/dev/vhci`, containers can use Bluetooth without USB passthrough.

**Option A: D-Bus / BlueZ access (recommended)**

Mount the host D-Bus socket so the container talks to the host's `bluetoothd`:

```bash
docker run --rm -it \
  -v /var/run/dbus:/var/run/dbus \
  your-image
```

**Option B: Direct raw HCI access**

Pass the following options to the container:

```bash
--net=host --cap-add=NET_ADMIN --cap-add=NET_RAW
```

Stop host `bluetoothd` if the container manages `hci0` exclusively via `HCI_CHANNEL_RAW` / `HCI_CHANNEL_USER`.

Running into errors on Linux? Jump to [Troubleshooting and Common Errors](#troubleshooting-and-common-errors).

---

## 2. Windows Host Setup

Windows requires a custom KMDF BTHX bus driver (`VirtualBth.sys`) and `pc/bridge_win.py`.

### Step 1: Enable Windows Test-Signing (Required once)

Open **PowerShell as Administrator** and run:

```powershell
bcdedit /set testsigning on
```

Reboot Windows for the setting to take effect.

If Secure Boot blocks this, see [Windows: `bcdedit` blocked by Secure Boot](#windows-bcdedit-blocked-by-secure-boot).

### Step 2: Install the Driver

Either download `VirtualBth-win64-v0.1.0-alpha.zip` from **Releases** and extract it, or build from source using the Windows Driver Kit (WDK):

```powershell
.\driver\build_driver.ps1
.\driver\install_driver.ps1
```

### Step 3: Start the Windows Bridge Listener

```powershell
.\pc\start_bridge.ps1
```

If your PC has multiple network adapters (Ethernet, Wi-Fi, Tailscale, WSL/Hyper-V), pass the exact IPv4 address the phone will connect to:

```powershell
.\pc\start_bridge.ps1 -PhoneAddress 192.168.1.50
```

The script opens TCP port `9000` in Windows Firewall and starts `pc/bridge_win.py`.

As soon as the phone connects, the **VirtualBth** Bluetooth adapter appears in Device Manager and Windows Settings.

If Windows fails to install the driver or the radio does not appear, jump to [Troubleshooting and Common Errors](#troubleshooting-and-common-errors).

---

## 3. Android Phone Bridge Setup (Root Required)

The phone must be rooted (`su`) because the bridge needs direct access to `/dev/ttyHS*` or `/dev/smd*` and `/vendor/lib/libbt-vendor.so`.

### Supported Out of the Box

- `android/huawei_bt_bridge.c` — Broadcom / HiSilicon UART controllers (tested on Huawei P9 Lite, 32-bit ARM).
- `android/j5_bt_bridge.c` — Qualcomm SMD controllers (tested on Samsung Galaxy J5, 32-bit ARM).

### Step 1: Compile with Android NDK

Match the binary architecture to the phone's `libbt-vendor.so` (32-bit `armv7a` for the tested devices).

```bash
# Huawei / Broadcom / HiSilicon UART
armv7a-linux-androideabi21-clang -O2 -Wall -pthread \
  android/huawei_bt_bridge.c -ldl -o huawei_bt_bridge

# Samsung J5 / Qualcomm SMD
armv7a-linux-androideabi21-clang -O2 -Wall -pthread \
  android/j5_bt_bridge.c -ldl -o j5_bt_bridge
```

### Step 2: Push to the Phone and Run as Root

1. Copy the binary to `/data/local/tmp/` on the phone (`adb push`, SSH, or local terminal) and make it executable:

   ```bash
   chmod +x /data/local/tmp/huawei_bt_bridge
   ```

2. **Stop Android's built-in Bluetooth stack** so it releases the hardware UART/SMD device:

   ```bash
   su -c "service call bluetooth_manager 8; killall -9 com.android.bluetooth"
   ```

3. Start the bridge pointing to your Linux or Windows host IP:

   ```bash
   su -c "LD_LIBRARY_PATH=/vendor/lib:/system/lib /data/local/tmp/huawei_bt_bridge <HOST_IP> 9000"
   ```

If the phone bridge crashes, fails to load `libbt-vendor.so`, or times out, jump to [Troubleshooting and Common Errors](#troubleshooting-and-common-errors).

---

## 4. Linux-to-Linux Adapter Forwarding

You can also forward a physical `hciX` adapter from one Linux machine to another over TCP.

### Compile

```bash
gcc -O2 -Wall -pthread linux/linux_bt_server.c -o linux/linux_bt_server
gcc -O2 -Wall -pthread linux/linux_bt_uart.c -o linux/linux_bt_uart
```

### Machine A (Physical Adapter)

Connects to Machine B on port `9000`:

```bash
sudo ./linux/linux_bt_server 0 <MACHINE_B_IP> 9000
```

### Machine B (Virtual Adapter)

Receives the virtual `hci0` via `/dev/vhci`:

```bash
sudo ./linux/linux_bt_client 9000
```

Sample systemd units for auto-restarting the Linux bridges on disconnect are included in `linux/systemd/`.

---

## Adding Support for Other Phones

Every Android SoC vendor (Broadcom, Qualcomm, MediaTek, Exynos) uses slightly different `libbt-vendor.so` opcodes or `/dev/tty*` / `/dev/smd*` device nodes.

- **If you want to port your phone yourself:** Follow [`CONTRIBUTING.md`](CONTRIBUTING.md) and submit a Pull Request with a new `android/<device>_bt_bridge.c` file.
- **If you need help adding your phone:** Open a GitHub Issue with:

  1. Exact phone model, SoC, and Android version.
  2. Output of `ls -la /vendor/lib*/libbt-vendor.so` and `file /vendor/lib*/libbt-vendor.so` from a root shell.
  3. Output of `ls -la /dev/ttyHS* /dev/ttyS* /dev/smd* /dev/bt* 2>/dev/null`.
  4. Whether you are available to run test binaries on the device via ADB/SSH so we can verify firmware initialization together.

---

## Troubleshooting and Common Errors

### Linux: `/dev/vhci` not found

**Cause:** `hci_vhci` is not loaded, or you are inside a minimal container/VPS kernel built without `CONFIG_BT_HCIVHCI`.

**Fix:**

```bash
sudo modprobe hci_vhci
ls -l /dev/vhci
```

If `modprobe` says `Module hci_vhci not found`, install your distro's full kernel extras package (e.g., `sudo apt install linux-modules-extra-$(uname -r)` on Ubuntu/Debian) or switch from an LXC container to a KVM VM / bare-metal kernel.

### Linux: `Device or resource busy` (`EBUSY`) when starting `linux_bt_server`

**Cause:** `bluetoothd` still holds the physical `hciX` adapter.

**Fix:** `linux_bt_server` uses `HCI_CHANNEL_USER`, which requires the interface to be down first:

```bash
sudo hciconfig hci0 down
sudo ./linux/linux_bt_server 0 <TARGET_IP> 9000
```

### Android: `dlopen failed` or `wrong ELF class`

**Cause:** 32-bit vs 64-bit mismatch between your compiled binary and `libbt-vendor.so`, or missing `/vendor/lib` in `LD_LIBRARY_PATH`.

**Fix:** Check `file /vendor/lib*/libbt-vendor.so` on the phone:

- If `32-bit`, compile with `armv7a-linux-androideabi21-clang` and run with `LD_LIBRARY_PATH=/vendor/lib:/system/lib`.
- If `64-bit`, compile with `aarch64-linux-android21-clang` and run with `LD_LIBRARY_PATH=/vendor/lib64:/system/lib64`.

### Android: Firmware config timeout or UART/SMD open failure

**Cause:** Android's native `com.android.bluetooth` service is still running and locking `/dev/ttyHS*` or `/dev/smd*`.

**Fix:** Kill it and disable Bluetooth in Android Settings before launching the bridge:

```bash
su -c "svc bluetooth disable; service call bluetooth_manager 8; killall -9 com.android.bluetooth"
```

### Windows: `bcdedit` blocked by Secure Boot

**Cause:** UEFI Secure Boot refuses `bcdedit /set testsigning on` (`The value is protected by Secure Boot policy`).

**Fix:** Reboot into UEFI/BIOS settings, temporarily disable **Secure Boot**, boot Windows, run `bcdedit /set testsigning on` as Administrator, and reboot once more.

### Windows: `CreateFileW` fails or `VirtualBth` radio never appears

**Cause:** Driver is not installed, `testsigning` is off, or `bridge_win.py` was not run as Administrator.

**Fix:**

1. Run `bcdedit` in an Admin terminal and confirm `testsigning Yes` is listed.
2. Re-run `.\driver\install_driver.ps1` as Administrator.
3. Check **Device Manager → System devices** for `VirtualBth`. The **Bluetooth** child device only enumerates *after* the phone connects over TCP.

### Phone cannot connect to Host (`Connection refused` / timeout)

**Cause:** Firewall blocking port `9000`, wrong host IP, or Wi-Fi AP client isolation.

**Fix:**

- Verify the host is listening:
  - Linux: `ss -tulpn | grep 9000`
  - Windows: `netstat -ano | findstr 9000`
- If on public/campus/hotel Wi-Fi with client isolation, connect both devices to **Tailscale** or **WireGuard** and pass the host's VPN IP to the phone bridge.

### Bluetooth connects, discovery works, but audio calls (HFP/SCO) have no sound

**Expected limitation:** This bridge currently forwards **HCI Commands (`0x01`), ACL Data (`0x02`), and Events (`0x04`)** (BLE, HID mice/keyboards, file transfers, serial/RFCOMM, gamepads).

Synchronous audio (`SCO` / `0x03`) is not implemented yet.

---

## License

Licensed under the **GNU General Public License v3.0** — see [`LICENSE`](LICENSE).



clang -O2 -Wall -Wextra -pthread bt_bridge_core.c backend_libbt_vendor.c backend_huawei.c -ldl -o bt_bridge
su -c './bt_bridge 9000 huawei'
