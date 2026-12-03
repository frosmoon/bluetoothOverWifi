# Repository guidance

## Project boundaries

- The maintained end-to-end implementation is the Windows KMDF driver (`Driver.c`) and bridge (`bridge_win.py`) connected to the rooted Huawei Android bridge (`huawei_bt_bridge.c`).
- `pc.py` and `driver_wifi_pipe.py` implement a legacy virtual-COM framing path. `j5_bt_bridge.c` and the `linux_bt_*.c` files are independent experiments. Do not assume changes to one protocol apply to another.
- `android.java` is currently empty. Do not treat it as an Android app entry point.

## Working conventions

- Preserve packet framing and IOCTL structure compatibility across `Driver.c`, `bridge_win.py`, and `huawei_bt_bridge.c`; document protocol changes in `docs/protocol.md` and the README.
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
