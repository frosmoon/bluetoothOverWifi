# Repository guidance

> **If you are an AI agent:** Read this file, `README.md`, `CONTRIBUTING.md`, and `docs/` thoroughly before modifying anything. Stick strictly to the repo's maintained architecture, wire framing, and ABI contracts—do not invent protocols, reintroduce deleted legacy files (`huawei_bt_bridge.c`, `j5_bt_bridge.c`, `bt_probe.sh`, `bt_bridge_core.c`), or commit compiled binaries.

## Project boundaries

- **Android (`android/`):** Modular rooted bridge daemon (`android/bt_bridge.c`) that dynamically loads device backend plugins implementing `android/bt_backend.h` (`backend_huawei.c` verified on HiSilicon `/dev/hwbt`; `backend_libbt_vendor.c` and `backend_chardev.c` for AOSP `libbt-vendor.so` and raw char devices). Listens on TCP port `9000` and streams raw HCI H4 packets.
- **Windows (`driver/`, `pc/`):** KMDF BTHX transport driver (`driver/Driver.c`) paired with an outbound Python client (`pc/bridge_win.py -c <PHONE_IP>`, wrapped by `pc/start_bridge.ps1`). Windows opens zero inbound listening ports.
- **Linux (`linux/`):** Verified `/dev/vhci` virtual adapter client (`linux/linux_bt_client.c`), physical adapter forwarder (`linux/linux_bt_server.c`), and UART PTY bridge (`linux/linux_bt_uart.c`) speaking the same raw H4-over-TCP stream.

## Working conventions

- Preserve packet framing and IOCTL structure compatibility across `driver/Driver.c`, `pc/bridge_win.py`, `android/bt_bridge.c`, and `linux/linux_bt_*.c`; document any protocol change in `docs/protocol.md` and `README.md`.
- Preserve the plugin ABI contract in `android/bt_backend.h` (`BT_BACKEND_ABI_VERSION` and `bt_backend_entry()`).
- For kernel changes, inspect request ownership, queue synchronization, cancellation, buffer lengths, and device teardown paths together. Prefer explicit bounds and status handling.
- For socket changes, account for partial reads/writes, disconnects, reconnects, and shutdown from either forwarding thread.
- Keep documentation factual about what has actually been built and tested on hardware. Do not claim target-platform validation without evidence.
- Never commit generated binaries (`android/bt_bridge`, `linux_bt_*`), `.so` plugins, Python bytecode, driver build outputs, or signing keys.

## Validation

- No automated test suite is defined. Do not add or run tests unless requested. Use static review and syntax/build checks only when asked and the target toolchain is available.
- Windows driver build/runtime validation requires Windows and the WDK; Android backend runtime validation requires the matching rooted device, vendor HAL/device node, and radio hardware.

## Documentation

- Keep setup in `README.md`, plugin porting rules in `CONTRIBUTING.md`, component/ownership details in `docs/architecture.md`, byte layouts in `docs/protocol.md`, audit/verification status in `docs/audit.md`, and failure diagnosis in `docs/troubleshooting.md`.
- Record confirmed defects and unresolved risks with clear evidence and impact; distinguish them from hypotheses.
