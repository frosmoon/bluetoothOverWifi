# Static audit findings

This is a source review, not a runtime or Windows kernel verification. The changes listed as fixed were made during this review. The unresolved items need target-platform validation or design decisions.

## Fixed

- `driver_wifi_pipe.py` used one `recv(2)` for a TCP length header. TCP can split the header, so a valid frame could be dropped or misparsed. It now reads exact lengths and rejects an empty frame.
- `driver_wifi_pipe.py` used ctypes' default `int` return type for `CreateFileW`, which truncates handles in 64-bit Python. It now declares Win32 signatures and propagates IOCTL failures.
- The legacy driver bridge's 2048-byte output buffer was smaller than the driver's 4096-byte packet cap plus context header. It now allocates 4101 bytes.
- Socket forwarding in the C bridges could receive `SIGPIPE` when a peer disconnected, terminating the process before reconnect/cleanup. Socket sends now suppress `SIGPIPE`; device write loops stop if a write unexpectedly returns zero instead of spinning forever. In `linux_bt_uart.c`, socket sends and PTY writes use separate helpers because `send()` only accepts sockets.
- The Huawei phone bridge silently accepted malformed ports and unchecked IPv4 addresses. It now validates both inputs.
- Cross-thread state used by the Huawei and J5 C bridges was declared `volatile`, which does not make concurrent access safe in C. Those stop/session flags are now atomic.
- The Windows build script sorted WDK include versions as text and could pick an older kit. Its package INF also stayed pinned to KMDF 1.33 when the script selected a fallback KMDF version. The script now sorts numeric versions and writes the selected version into the generated package INF.

## Unresolved high-impact risks

- **Unauthenticated privileged listener:** `bridge_win.py` listens on every IPv4 interface at TCP 9000, and `start_bridge.ps1` creates an inbound firewall allow rule for all profiles. The bridge has no authentication or encryption. A reachable peer can inject HCI commands/ACL traffic into the attached Bluetooth controller. Restrict access to a trusted network and remove the firewall rule when finished; a production deployment needs an explicit access-control design.
- **Kernel lifecycle race needs WDK review:** `Driver.c` reads shared `WDFDEVICE`, `WDFCHILDLIST`, and `WDFQUEUE` handles under `g_Vbth.Lock`, releases the lock, then purges or uses the handles. Device/queue cleanup callbacks can clear those shared fields. A teardown racing a bridge IOCTL may use an object while its cleanup is underway. Review object references and teardown serialization with WDF verifier on Windows before treating the driver as stable.
- **Driver not built or run here:** no Windows WDK was available in this environment. Compile failures, incorrect BTHX contract assumptions, PnP issues, verifier failures, or a kernel crash remain possible until tested on a disposable Windows machine.
- **Phone vendor ABI assumptions:** the Huawei executable calls a device-specific vendor library through locally declared ABI structures and function pointers. A library/version mismatch can corrupt memory, hang during firmware setup, or fail to bring up Bluetooth.
- **Test signing can block installation:** the build script creates/trusts a test certificate but does not enable Windows test-signing mode. Secure Boot and machine policy can prevent test-signing, leaving the driver package unusable even when compilation/signing succeeds.

## Other defects and limitations found

- `j5_bt_bridge.c` reports firmware configuration completion but proceeds to open SMD channels even after timeout or a failure result. That can start with an uninitialized controller. It is an experimental path and was not changed as part of the maintained Huawei flow.
- The Linux bridge programs parse ports using `atoi` and narrow them to 16 bits without validation. Invalid or out-of-range values can bind/connect to an unintended port.
- `linux_bt_uart.c`, `linux_bt_client.c`, and `linux_bt_server.c` accept one connection and exit after disconnect; they are not reconnecting servers/clients. This is a reliability limitation, not data corruption.
- `start_bridge.ps1` selects the first non-loopback IPv4 address. On machines with multiple active network adapters, it can print an address the phone cannot reach.
- No tests or target builds were run as part of this review. Existing untracked executable `linux_bt_uart` was left untouched.
