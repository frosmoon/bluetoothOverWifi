# Adding Support for a New Android Device

Device backends are modular plugins loaded at runtime by `android/bt_bridge.c` (`-f backend_<name>.c` or `-f backend_<name>.so`).

```text
android/backend_<device_or_soc>.c
```

## 1. Wire Protocol Contract (Phone ↔ Host)

`android/bt_bridge` listens on TCP port `9000`, and the host (`pc/bridge_win.py -c <PHONE_IP>`) connects outbound as a TCP client.

After session setup, the stream carries **concatenated HCI H4 packets with no outer length prefix**. Android accepts a plain H4 stream or the optional 12-byte `BTMAC\x01` preface followed by a requested Bluetooth address. The preface is defined in `docs/protocol.md`; it is not authentication. Backends that support custom addresses should implement `.set_bdaddr` and report failures accurately.

| Direction | H4 Type | Header & Payload | Total Bytes |
|---|---|---|---|
| Host → Phone | `0x01` (Command) | `opcode` (2B LE), `param_len` (1B), `params` | `4 + param_len` |
| Bidirectional | `0x02` (ACL Data) | `handle_flags` (2B LE), `data_len` (2B LE), `data` | `5 + data_len` |
| Phone → Host | `0x04` (Event) | `event_code` (1B), `param_len` (1B), `params` | `3 + param_len` |

### Transport Requirements

- TCP reads can return partial packets. `bt_bridge.c` handles H4 frame reassembly (`h4_expected_len`) and full-buffer writes (`send_all`) on the socket side.
- Your backend plugin's `read_h4()` / `write_h4()` functions must speak standard H4 frames (`0x01`, `0x02`, `0x04`) to `bt_bridge.c`.
- If the underlying kernel node (such as split Qualcomm SMD channels) omits the H4 type byte, prepend or strip it inside your plugin.

## 2. Backend Plugin ABI (`android/bt_backend.h`)

Every plugin includes `bt_backend.h`, sets `.abi_version = BT_BACKEND_ABI_VERSION`, and exports `bt_backend_entry()`.

```c
#include "bt_backend.h"

static bt_backend_t my_backend = {
    .abi_version = BT_BACKEND_ABI_VERSION,
    .name        = "my-soc",
    .open        = my_open,     /* return number of pollable fds written to fds[] */
    .write_h4    = my_write_h4, /* write one complete H4 packet to controller */
    .read_h4     = my_read_h4,  /* read from fds[fd_idx] into buf */
    .close       = my_close,    /* power down / close fds */
    .ctx         = NULL,
};

BT_EXPORT bt_backend_t *bt_backend_entry(void) {
    return &my_backend;
}
```

## 3. Porting Checklist for a New Phone

### 3.1. Inspect Hardware & Vendor Libraries

Run `bt_bridge --device-info` from a root shell on the target phone (or check manually):

```bash
./bt_bridge --device-info
ls -la /vendor/lib/libbt-vendor.so /vendor/lib64/libbt-vendor.so
file /vendor/lib*/libbt-vendor.so
```

**Critical:** `bt_bridge` and any `.so` plugin must match the bitness of `libbt-vendor.so` (`32-bit` vs. `64-bit`).

### 3.2. Choose a Starting Template

- **Direct H4 character device / custom vendor init** (e.g., `/dev/hwbt`): use `android/backend_huawei.c`.
- **Standard AOSP `libbt-vendor.so`** (`BT_VND_OP_POWER_CTRL`, `BT_VND_OP_FW_CFG`, `BT_VND_OP_USERIAL_OPEN`): use `android/backend_libbt_vendor.c`.
- **Raw H4 character device without firmware upload** (`/dev/stpbt`, `/dev/hci_smd`, `/dev/ttyBT0`): use `android/backend_chardev.c`.

### 3.3. Stop Android's Native Bluetooth Stack

Before testing, stop the native Bluetooth service from a root shell:

```bash
svc bluetooth disable
service call bluetooth_manager 8
killall -9 com.android.bluetooth
```

## 4. Pull Request Rules

- **No compiled binaries:** Do not commit ELF executables, `.so`, `.sys`, `.cat`, `.pfx`, or `.o` files.
- **Implement `bt_backend.h` cleanly:** Keep TCP/socket logic out of backend plugins. `bt_bridge.c` owns networking and H4 stream framing.
- **Document device details:** Add a header comment at the top of `android/backend_<device>.c` and list the verified device in `README.md` (phone model, SoC, Android version, vendor HAL path, and architecture).
