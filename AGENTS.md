# Repository guidance

> **If you are an AI agent:** Read this file, `README.md`, `CONTRIBUTING.md`, and `docs/` thoroughly before modifying anything. Stick strictly to the repo's maintained architecture, wire framing, and ABI contracts—do not invent protocols, reintroduce deleted legacy files (`huawei_bt_bridge.c`, `j5_bt_bridge.c`, `bt_probe.sh`, `bt_bridge_core.c`), or commit compiled binaries.

## Project boundaries

- **Android (`android/`):** Modular rooted controller daemon (`android/bt_bridge.c`) that dynamically loads device backend plugins implementing `android/bt_backend.h` (`backend_huawei.c` verified on HiSilicon `/dev/hwbt`; `backend_qcom_smd.c`, `backend_j5.c`, `backend_libbt_vendor.c`, and `backend_chardev.c` for Qualcomm SMD, AOSP `libbt-vendor.so`, and raw char devices). Supports TCP listen (`:9000`) and outbound connect (`-c <PEER_IPV4>`). No Android host-adapter endpoint exists in this checkout.
- **Windows (`driver/`, `pc/`):** KMDF BTHX host-adapter driver (`driver/Driver.c`) paired with `pc/bridge_win.py` (and `pc/start_bridge.ps1`), supporting both outbound `--connect <IP>` and inbound `--port <PORT>` modes. No Windows physical-controller endpoint exists yet (`BthPort.sys` exclusively locks native adapters; a Windows controller mode requires a WinUSB/`libusb` dongle backend).
- **Linux (`linux/`):** `/dev/vhci` virtual host-adapter client (`linux/linux_bt_client.c`), physical `HCI_CHANNEL_USER` adapter forwarder (`linux/linux_bt_server.c`), and UART PTY bridge (`linux/linux_bt_uart.c`), each supporting TCP listen and connect modes.

## Working conventions

- Preserve packet framing and IOCTL structure compatibility across `driver/Driver.c`, `pc/bridge_win.py`, `android/bt_bridge.c`, and `linux/linux_bt_*.c`; document any protocol change in `docs/protocol.md` and `README.md`.
- Preserve the plugin ABI contract in `android/bt_backend.h` (`BT_BACKEND_ABI_VERSION` and `bt_backend_entry()`).
- For kernel changes, inspect request ownership, queue synchronization, cancellation, buffer lengths, and device teardown paths together. Prefer explicit bounds and status handling.
- For socket changes, account for partial reads/writes, disconnects, reconnects, and shutdown from either forwarding thread.
- Keep documentation factual about what has actually been built and tested on hardware. Do not claim target-platform validation without evidence.
- Never commit generated binaries (`android/bt_bridge`, `linux_bt_*`), `.so` plugins, Python bytecode, driver build outputs, or signing keys.

## Build & test command inventory

Run only the commands supported by the current host toolchain:

- **Linux user-space tools (`linux/`):**
  ```bash
  make -C linux

```

- **Android daemon & plugins (`android/` — on-device Termux `clang` or Android NDK):**

  ```shell
  clang -O2 -Wall -Wextra -rdynamic -pthread android/bt_bridge.c -ldl -o bt_bridge
  clang -shared -fPIC -O2 -Wall android/backend_qcom_smd.c -ldl -o backend_qcom_smd.so

  ```
  *(Note: Android's `/system/bin/sh` under `su -c` ignores inline `PATH=... cmd` prefixes; use `export PATH=...;` if invoking `clang` from a root subshell.)*
- **Windows Python bridge syntax/compile check (`pc/`):**

  ```shell
  python3 -m py_compile pc/bridge_win.py

  ```
- **Windows KMDF driver (`driver/` — requires Windows + MSVC + WDK):**

  ```powershell
  .\driver\build_driver.ps1
  .\driver\pkg\install_driver.ps1

  ```
- **Automated tests (`tests/` — to be added in Phase 5):** Run C unit/loopback test binaries via `make -C tests test` (or `ctest`) and Python protocol tests via `python3 -m unittest discover -s tests`.
- **Hardware validation requirements:** Windows driver runtime requires Windows with test-signing enabled (`bcdedit /set testsigning on`); Linux `/dev/vhci` requires `modprobe hci_vhci`; Android backend runtime requires the matching rooted device, vendor HAL/device node, and physical radio.

## Documentation

- Keep setup in `README.md`, plugin porting rules in `CONTRIBUTING.md`, component/ownership details in `docs/architecture.md`, byte layouts in `docs/protocol.md`, audit/verification status in `docs/audit.md`, and failure diagnosis in `docs/troubleshooting.md`.
- Record confirmed defects and unresolved risks with clear evidence and impact; distinguish them from hypotheses.

## Active cross-platform rewrite requirements

`docs/protocol.md` is the source of truth for the cross-platform wire protocol. It currently documents the deployed v1 behavior and a v2 negotiation target. **V2 and transport authentication are not implemented yet, so do not describe the all-pairs rewrite as complete.** Keep the README compatibility matrix and claims aligned with the protocol and audit docs.

- TCP listen/connect direction must be independent of Bluetooth roles. Every endpoint that has an applicable host/controller/relay backend should support either socket direction; negotiate roles/capabilities rather than infer them from who called `connect()`.
- Address identity has two meanings: the address reported to the host and the address the controller actually uses over the air. They must agree. Never implement a virtual identity by rewriting only `HCI_Read_BD_ADDR`. BR/EDR public BD_ADDR programming needs controller-specific support; LE random addresses are separate HCI procedures.
- Identity negotiation must report passthrough, programmed, unsupported, or failed, plus the actual address when known. Reject a requested identity when the controller backend cannot apply it.
- Negotiate supported H4 types and frame limits. Handle command, event, ACL, SCO, and ISO only where the complete local path supports them. Keep packet framing and Windows IOCTL ABI contracts documented and synchronized.
- Reconnect without tearing down a controller or virtual adapter unless the backend requires it. Test disconnects from either direction and record hardware/runtime evidence before claiming support.
- Cross-platform target pairs are Linux↔Linux, Linux↔Android, Linux↔Windows, Android↔Windows, Android↔Android, and Windows↔Windows, subject to endpoint/backend capabilities. A host-only endpoint cannot be paired directly with another host-only endpoint; if a listed pair lacks one role, document the missing backend rather than claiming compatibility.

### Current rewrite state in the checkout

- `docs/protocol.md` specifies v2 `BTHP` `HELLO`/`HELLO_ACK` framing and the current v1 compatibility matrix. The v2 messages are documentation only; platform code still uses v1.
- `android/bt_bridge.c` supports listen/connect v1 modes and accepts optional v1 `BTMAC` or plain H4. Android connect mode is passthrough only in v1.
- `linux/linux_bt_client.c` supports listen/connect and `--mac passthrough|virtual:<BD_ADDR>`. Virtual mode sends the v1 `BTMAC` request; it does not by itself guarantee controller programming.
- `linux/linux_bt_client.c` now keeps `/dev/vhci` open across TCP reconnects; verify the target kernel's queue behavior before treating reconnect behavior as validated.
- `linux/linux_bt_server.c` supports listen/connect. Listener mode consumes v1 `BTMAC` but retains the physical adapter identity.
- `linux/linux_bt_uart.c` supports listen/connect, but its new connect path has not been runtime-verified.
- `android/backend_qcom_smd.c` no longer spoofs `HCI_Read_BD_ADDR` when controller programming fails. Preserve this behavior.

## Phased TODO (Protocol v2, Auth, Backends & Testing)

### Phase 1 — Protocol v2 Framing & Negotiation (`docs/protocol.md` + C/Python codec)

- [ ] Align `docs/protocol.md` `BTHP` (`HELLO` / `HELLO_ACK` / `ERROR` / `DATA`) wire spec with exact byte offsets, error codes, and v1 detection rules.
- [ ] Implement shared C (`common/bthp.c`, `common/bthp.h`) and Python (`pc/bthp.py`) framing codecs handling partial reads/writes, strict length checks, and version negotiation.
- [ ] Negotiate endpoint role (`HOST` vs. `CONTROLLER`), supported H4 packet bitmask (`CMD`, `ACL`, `SCO`, `EVT`, `ISO`), and max frame size independent of TCP `listen`/`connect` direction.
- [ ] Implement symmetric `BD_ADDR` negotiation (`PASSTHROUGH`, `REQUEST_MAC` -> `PROGRAMMED` / `UNSUPPORTED` / `FAILED` + active `BD_ADDR`), rejecting the session cleanly when a requested MAC cannot be applied on-air.
- [ ] Preserve deliberate v1 fallback (`BTMAC\x01` or raw H4) only when explicitly enabled and unauthenticated mode is permitted.

### Phase 2 — Mutual Authentication & Transport Encryption

- [ ] Add mutual `X25519` + Pre-Shared Key (`PSK`) handshake (e.g., Noise `IKpsk2` / `XXpsk3` or pinned-PSK ephemeral DH) immediately after TCP connect, before `HELLO`/`HELLO_ACK` or radio enable.
- [ ] Wrap all post-handshake `BTHP` frames in AEAD (`ChaCha20-Poly1305` or `AES-256-GCM`) with per-direction monotonic sequence nonces (prevents sniffing, MITM, replay, and cross-session packet injection).
- [ ] Add `--psk` / `--psk-file` CLI flags and key-generation helper across `pc/bridge_win.py`, `android/bt_bridge.c`, and `linux/linux_bt_*.c`.
- [ ] Fail closed with constant-time tag checks and explicit disconnect logging on authentication failure.

### Phase 3 — Cross-Platform Endpoints & Backend Parity

- [ ] Wire `BTHP` v2 + auth into `android/bt_bridge.c`, `pc/bridge_win.py`, `linux/linux_bt_client.c`, `linux/linux_bt_server.c`, and `linux/linux_bt_uart.c` for both TCP listen and connect directions.
- [ ] Upgrade `android/bt_backend.h` and backends (`backend_qcom_smd.c`, `backend_huawei.c`, `backend_libbt_vendor.c`, `backend_j5.c`, `backend_chardev.c`) to report H4 capabilities and `BD_ADDR` programming results without HCI response spoofing.
- [ ] **Windows controller role:** Add a WinUSB/`libusb` controller-provider mode for secondary USB Bluetooth dongles (documenting that native `BthPort.sys` adapters cannot be hijacked directly).
- [ ] **Android host role:** Evaluate and either implement behind explicit kernel `CONFIG_BT_HCIVHCI` / HAL detection or keep explicitly marked unsupported in the compatibility matrix.

### Phase 4 — Reliability, Buffer Isolation & Lifecycle

- [ ] Flush/drain in-flight kernel, `/dev/vhci`, SMD, and driver queues on disconnect so stale events or ACL frames never leak across sessions.
- [ ] Keep persistent virtual adapters (`VirtualBth` PDO and `/dev/vhci`) alive across reconnects while cleanly toggling radio state.
- [ ] Enforce strict per-packet-type size bounds (`MAX_ACL_PACKET`, HCI command/event limits) before forwarding to kernel IOCTLs or `/dev/vhci`.
- [ ] Verify clean signal handling (`SIGINT`/`SIGTERM`/console close) and Android Bluetooth service restoration when `-r` is used.

### Phase 5 — Automated Verification & Documentation Sync

- [ ] Build automated unit and loopback TCP integration tests (`tests/`) covering:
  - `BTHP` handshake parsing, partial TCP reads/writes, and version/role mismatch rejection.
  - Mutual auth pass/fail, tampered ciphertext/nonce rejection, and unauthenticated peer rejection.
  - Capability and H4 packet-type negotiation.
  - `BD_ADDR` negotiation (`PASSTHROUGH`, `PROGRAMMED`, `UNSUPPORTED`, `FAILED`) with zero fake `0x1009` responses.
  - Malformed, truncated, and oversized packet rejection.
  - Both TCP directions (`listen` vs. `connect`), reconnects, and cross-session isolation.
  - Backward compatibility with v1 peers where configured.
