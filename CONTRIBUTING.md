# Adding Support for a New Android Device

New device bridges live in `android/` as standalone C files:

```text
android/<device_or_soc>_bt_bridge.c
```

Do not modify `huawei_bt_bridge.c` or `j5_bt_bridge.c` unless fixing a shared bug.

## 1. Wire Protocol Contract (Host ↔ Phone)

The host (`pc/bridge_win.py` or `linux/linux_bt_client.c`) listens on TCP port `9000` and expects a raw stream of **concatenated HCI H4 packets with no outer length prefix**.

| Direction | H4 Type | Header & Payload | Total Bytes |
|:---|:---|:---|:---|
| Host → Phone | `0x01` (Command) | `opcode` (2B LE), `param_len` (1B), `params` | `4 + param_len` |
| Bidirectional | `0x02` (ACL Data) | `handle_flags` (2B LE), `data_len` (2B LE), `data` | `5 + data_len` |
| Phone → Host | `0x04` (Event) | `event_code` (1B), `param_len` (1B), `params` | `3 + param_len` |

### Transport Requirements

- TCP reads can return partial packets. Always read the fixed header first, then loop until the exact declared payload length arrives.
- Suppress `SIGPIPE` on socket writes using `MSG_NOSIGNAL`.

## 2. Porting Checklist for a New Phone

### 2.1. Check the Vendor HAL Binary and Architecture

Run the following commands from a root shell on the target phone:

```sh
ls -la /vendor/lib/libbt-vendor.so /vendor/lib64/libbt-vendor.so
file /vendor/lib*/libbt-vendor.so
```

**Critical:** The bridge binary's architecture must match `libbt-vendor.so`.

- A 32-bit `armv7a` `.so` requires a 32-bit bridge binary.
- A 64-bit `aarch64` `.so` requires a 64-bit bridge binary.

### 2.2. Identify the Bluetooth Transport Model

Choose the appropriate implementation based on the device's Bluetooth architecture.

**Single UART FD (Broadcom / HiSilicon / MediaTek)**

`BT_VND_OP_USERIAL_OPEN` returns one file descriptor carrying standard H4 packets (`0x01`, `0x02`, `0x04`).

Use `android/huawei_bt_bridge.c` as your template.

**Split SMD / Character Devices (Older Qualcomm)**

`BT_VND_OP_USERIAL_OPEN` returns separate file descriptors for HCI Commands/Events and ACL data. The H4 type byte is implied by the file descriptor used for reading or writing.

Use `android/j5_bt_bridge.c` as your template.

**Raw TTY / SMD Without Vendor `.so`**

If the controller already has firmware loaded or does not require firmware initialization, open the appropriate device directly:

- `/dev/ttyHS*`
- `/dev/smd*`

Configure the device using `termios` raw mode and relay H4 frames.

### 2.3. Stop Android's Native Bluetooth Stack

Before testing, stop the native Bluetooth service from a root shell:

```sh
service call bluetooth_manager 8
killall -9 com.android.bluetooth
```

## 3. Pull Request Rules

All contributions must follow these requirements:

- **No compiled binaries:** Do not commit ELF executables, `.sys`, `.cat`, `.pfx`, or `.o` files.
- **No hardcoded IP addresses or ports:** Accept `<host_ip> [port]` through CLI arguments.
- **Validate addresses:** Use `inet_pton()` to validate the supplied host IP.
- **Document device details:** Add a header comment at the top of the `.c` file and document the same information in `README.md`.

The documentation must include:

1. Exact phone model.
2. SoC (System-on-Chip).
3. Android version.
4. Vendor HAL `.so` path.
5. NDK compilation command.

