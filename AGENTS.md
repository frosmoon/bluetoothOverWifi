# Repository guidance

## Project boundaries

- The maintained end-to-end implementation is the Windows KMDF driver (`driver/Driver.c`) and bridge (`pc/bridge_win.py`) connected to the rooted Huawei Android bridge (`android/huawei_bt_bridge.c`).
- Both `android/huawei_bt_bridge.c` (H4 UART) and `android/j5_bt_bridge.c` (Qualcomm SMD) are verified against `driver/Driver.c` and `pc/bridge_win.py`. The legacy `pc.py` and `driver_wifi_pipe.py` virtual-COM sources are not present in the current checkout. The `linux/linux_bt_*.c` files are independent experiments. Do not assume changes to one protocol apply to another.

## Working conventions

- Preserve packet framing and IOCTL structure compatibility across `driver/Driver.c`, `pc/bridge_win.py`, and `android/huawei_bt_bridge.c`; document protocol changes in `docs/protocol.md` and `README.md`.
- For kernel changes, inspect request ownership, queue synchronization, cancellation, buffer lengths, and device teardown paths together. Prefer explicit bounds and status handling.
- For socket changes, account for partial reads/writes, disconnects, reconnects, and shutdown from either forwarding thread.
- Keep the documentation factual about which paths are maintained and what has actually been built or run. Do not claim target-platform validation without evidence.
- Avoid committing generated binaries, Python bytecode, driver packages, or signing material unless the task explicitly requires them.

## Validation

- No automated test suite is currently defined. Do not add or run tests unless requested. Use static review and syntax/build checks only when the task calls for verification and the required target toolchain is available.
- Windows driver build/runtime validation requires Windows and the WDK; Huawei bridge runtime validation requires the matching rooted device, vendor library, and UART.

## Documentation

- Keep setup in `README.md`, component/ownership details in `docs/architecture.md`, byte layouts in `docs/protocol.md`, and failure diagnosis in `docs/troubleshooting.md`.
- Record confirmed defects and unresolved risks with clear evidence and impact; distinguish them from hypotheses.
